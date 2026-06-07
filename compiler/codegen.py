"""
SPECTRA → C code generator.
Walks the AST and emits C99-compatible source code that uses the
specton/tensor/memory runtime.
"""
import textwrap
from typing import List, Dict, Optional, Set

from .ast_nodes import (
    Node, Program, ImportStmt, FuncDef, Param, TypeAnnot, StructDef, FieldDef,
    Block, Assignment, AugAssignment, ReturnStmt,
    IfStmt, WaveIfStmt, ForStmt, WaveForStmt, WhileStmt, MatchStmt, MatchCase,
    ExprStmt, BinaryOp, UnaryOp, CallExpr, IndexExpr, AttributeExpr, MethodCall,
    Identifier, IntLiteral, FloatLiteral, StringLiteral, BoolLiteral, NullLiteral,
    SpectFixedLiteral, SpectRangeLiteral, SpectWaveLiteral,
    ArrayLiteral, AllocExpr, FreeStmt, CInlineBlock, CollapseExpr, SpreadExpr, RangeExpr,
)


class CodeGenError(Exception):
    def __init__(self, msg: str, node: Optional[Node] = None):
        line = getattr(node, 'line', 0) if node else 0
        super().__init__(f"CodeGen error at line {line}: {msg}")


# ---------------------------------------------------------------------------
# Type mapping helpers
# ---------------------------------------------------------------------------

_TYPE_MAP: Dict[str, str] = {
    "spect":       "Specton",
    "int":         "int",
    "float":       "float",
    "str":         "char*",
    "bool":        "int",
    "void":        "void",
    "byte":        "uint8_t",
    "SpectArray":  "SpectArray*",
    "SpectMatrix": "SpectMatrix*",
    "SpectTensor": "SpectTensor*",
    "decint":      "int",
    "wavfloat":    "Specton",
    # Commonly-used C types that may appear in annotations
    "uint8_t":     "uint8_t",
    "size_t":      "size_t",
    "char":        "char",
}

# Methods that are statements (i.e. they return void or the caller ignores the
# return value and we just want a bare function call terminated with ';').
_STMT_METHODS = {"print_wave"}


class CodeGen:
    def __init__(self):
        self.output: List[str] = []         # lines of C code
        self.indent_level: int = 0
        self.temp_counter: int = 0          # for unique temp variable names
        self.func_protos: List[str] = []    # forward declarations
        self.includes: Set[str] = set()     # extra #include lines
        self.in_unsafe: bool = False        # inside @unsafe function
        self.current_func: Optional[str] = None
        self._use_pthreads: bool = False    # set if any @parallel found
        # Struct names we've seen, so method dispatch can use Struct_method form
        self._struct_names: Set[str] = set()
        # Variable type table: name → C type string (e.g. "float", "int", "Specton*")
        # Populated whenever a typed declaration is generated.
        self._var_types: Dict[str, str] = {}
        # User-defined function return types: func_name → C type
        # Populated during the first pass over FuncDef nodes.
        self._func_return_types: Dict[str, str] = {}

    # ------------------------------------------------------------------ #
    # Core emit helpers                                                    #
    # ------------------------------------------------------------------ #

    def emit(self, line: str = "") -> None:
        """Append a line with current indentation."""
        if line:
            self.output.append("    " * self.indent_level + line)
        else:
            self.output.append("")

    def emit_raw(self, line: str) -> None:
        """Append a line without any indentation."""
        self.output.append(line)

    def indent(self) -> None:
        self.indent_level += 1

    def dedent(self) -> None:
        self.indent_level = max(0, self.indent_level - 1)

    def new_temp(self, prefix: str = "t") -> str:
        self.temp_counter += 1
        return f"_{prefix}_{self.temp_counter}"

    # ------------------------------------------------------------------ #
    # Main entry                                                           #
    # ------------------------------------------------------------------ #

    def generate(self, program: Program) -> str:
        """Walk the AST and return complete C source as a string."""
        # First pass: detect @parallel usage so preamble can include pthread.h
        self._scan_for_parallel(program)

        # Second pass: collect struct names for method name mangling
        for node in program.body:
            if isinstance(node, StructDef):
                self._struct_names.add(node.name)

        # Third pass: collect user-function return types so call-site type
        # inference can resolve them (e.g. dot_layer → SpectArray*).
        for node in program.body:
            if isinstance(node, FuncDef) and node.return_type is not None:
                ret_c = self.type_to_c(node.return_type)
                self._func_return_types[node.name] = ret_c

        self.gen_preamble()
        self.gen_program(program)
        return "\n".join(self.output) + "\n"

    def _scan_for_parallel(self, program: Program) -> None:
        for node in program.body:
            if isinstance(node, FuncDef):
                if "parallel" in node.decorators:
                    self._use_pthreads = True
                    return

    # ------------------------------------------------------------------ #
    # Preamble                                                             #
    # ------------------------------------------------------------------ #

    def gen_preamble(self) -> None:
        self.emit_raw('#include "../runtime/specton.h"')
        self.emit_raw('#include "../runtime/tensor.h"')
        self.emit_raw('#include "../runtime/memory.h"')
        self.emit_raw('#include <stdio.h>')
        self.emit_raw('#include <stdlib.h>')
        self.emit_raw('#include <string.h>')
        self.emit_raw('#include <math.h>')
        if self._use_pthreads:
            self.emit_raw('#include <pthread.h>')
        self.emit_raw("")

    # ------------------------------------------------------------------ #
    # Program                                                              #
    # ------------------------------------------------------------------ #

    def gen_program(self, node: Program) -> None:
        # Forward-declare all functions first
        proto_lines: List[str] = []
        for stmt in node.body:
            if isinstance(stmt, FuncDef):
                proto = self._func_proto(stmt)
                if proto:
                    proto_lines.append(proto + ";")
        if proto_lines:
            for p in proto_lines:
                self.emit_raw(p)
            self.emit_raw("")

        # Generate each top-level item
        for stmt in node.body:
            if isinstance(stmt, FuncDef):
                self.gen_func_def(stmt)
            elif isinstance(stmt, StructDef):
                self.gen_struct_def(stmt)
            elif isinstance(stmt, ImportStmt):
                self.gen_import(stmt)
            elif isinstance(stmt, CInlineBlock):
                self.gen_c_inline(stmt)
            elif isinstance(stmt, Assignment):
                # Top-level assignments become global variables
                c_type = self._infer_c_type_for_assignment(stmt)
                target = self.gen_expr(stmt.target)
                val = self.gen_expr(stmt.value)
                self.emit(f"{c_type} {target} = {val};")
            else:
                self.gen_stmt(stmt)

        # If we saw a "main" function in SPECTRA we already emitted it as
        # spectra_main(); here we add the real C main that calls it.
        # (gen_func_def handles the renaming)

    # ------------------------------------------------------------------ #
    # Import                                                               #
    # ------------------------------------------------------------------ #

    def gen_import(self, node: ImportStmt) -> None:
        if node.is_from:
            names = ", ".join(node.names)
            self.emit(f"/* import: from {node.module} import {names} */")
        else:
            alias = f" as {node.alias}" if node.alias else ""
            self.emit(f"/* import: {node.module}{alias} */")

    # ------------------------------------------------------------------ #
    # Function definition                                                  #
    # ------------------------------------------------------------------ #

    def _func_proto(self, node: FuncDef) -> str:
        """Return the C function prototype string (without '{' or ';')."""
        ret = self.type_to_c(node.return_type)
        name = node.name

        # Rename SPECTRA main to spectra_main
        if name == "main" and not node.is_method:
            name = "spectra_main"

        params = self._gen_param_list(node)
        return f"{ret} {name}({params})"

    def _gen_param_list(self, node: FuncDef) -> str:
        parts = []
        for p in node.params:
            if p.name == "self":
                # self becomes a pointer to the enclosing struct
                parts.append(f"{self.current_func or 'void'}* self")
            else:
                ptype = self.type_to_c(p.type_annot)
                parts.append(f"{ptype} {p.name}")
        return ", ".join(parts) if parts else "void"

    def gen_func_def(self, node: FuncDef, struct_name: Optional[str] = None) -> None:
        saved_func = self.current_func
        self.current_func = struct_name or node.name

        # Decorators
        if "parallel" in node.decorators:
            self.emit(f"/* @parallel: use pthreads to parallelize */")
        if "unsafe" in node.decorators:
            self.in_unsafe = True

        ret = self.type_to_c(node.return_type)

        if node.is_method and struct_name:
            c_name = f"{struct_name}_{node.name}"
        elif node.name == "main" and not node.is_method:
            c_name = "spectra_main"
        else:
            c_name = node.name

        # Build parameter list
        param_parts = []
        for p in node.params:
            if p.name == "self":
                param_parts.append(f"{struct_name}* self")
            else:
                ptype = self.type_to_c(p.type_annot)
                param_parts.append(f"{ptype} {p.name}")
        params_str = ", ".join(param_parts) if param_parts else "void"

        self.emit(f"{ret} {c_name}({params_str}) {{")
        self.indent()
        # Save outer scope, then build a fresh local scope.
        # Parameters are visible inside; locals are discarded on function exit.
        outer_var_types = dict(self._var_types)
        self._var_types = dict(self._var_types)   # copy — keeps globals visible
        for p in node.params:
            if p.name != "self" and p.type_annot is not None:
                self._var_types[p.name] = self.type_to_c(p.type_annot)
        for stmt in node.body:
            self.gen_stmt(stmt)
        # Restore outer scope
        self._var_types = outer_var_types
        self.dedent()
        self.emit("}")
        self.emit()

        # If this was the SPECTRA main, emit the real C main.
        if node.name == "main" and not node.is_method:
            self.emit("int main(int argc, char** argv) {")
            self.indent()
            self.emit("spectra_main();")
            self.emit("return 0;")
            self.dedent()
            self.emit("}")
            self.emit()

        self.in_unsafe = False
        self.current_func = saved_func

    # ------------------------------------------------------------------ #
    # Struct definition                                                    #
    # ------------------------------------------------------------------ #

    def gen_struct_def(self, node: StructDef) -> None:
        self.emit(f"typedef struct {{")
        self.indent()
        for field in node.fields:
            ftype = self.type_to_c(field.type_annot)
            self.emit(f"{ftype} {field.name};")
        self.dedent()
        self.emit(f"}} {node.name};")
        self.emit()

        # Generate methods
        for method in node.methods:
            method.is_method = True
            self.gen_func_def(method, struct_name=node.name)

    # ------------------------------------------------------------------ #
    # Block / statement dispatch                                           #
    # ------------------------------------------------------------------ #

    def gen_block(self, stmts: List[Node]) -> None:
        for stmt in stmts:
            self.gen_stmt(stmt)

    def gen_stmt(self, node: Node) -> None:
        if node is None:
            return
        if isinstance(node, Assignment):
            self.gen_assignment(node)
        elif isinstance(node, AugAssignment):
            self.gen_aug_assignment(node)
        elif isinstance(node, ReturnStmt):
            self.gen_return(node)
        elif isinstance(node, IfStmt):
            self.gen_if(node)
        elif isinstance(node, WaveIfStmt):
            self.gen_wave_if(node)
        elif isinstance(node, ForStmt):
            self.gen_for(node)
        elif isinstance(node, WaveForStmt):
            self.gen_wave_for(node)
        elif isinstance(node, WhileStmt):
            self.gen_while(node)
        elif isinstance(node, MatchStmt):
            self.gen_match(node)
        elif isinstance(node, FreeStmt):
            self.gen_free(node)
        elif isinstance(node, CInlineBlock):
            self.gen_c_inline(node)
        elif isinstance(node, ExprStmt):
            expr = self.gen_expr(node.expr)
            self.emit(f"{expr};")
        elif isinstance(node, Block):
            self.emit("{")
            self.indent()
            self.gen_block(node.stmts)
            self.dedent()
            self.emit("}")
        elif isinstance(node, FuncDef):
            self.gen_func_def(node)
        elif isinstance(node, StructDef):
            self.gen_struct_def(node)
        elif isinstance(node, ImportStmt):
            self.gen_import(node)
        # Unknown / unsupported nodes are silently ignored

    # ------------------------------------------------------------------ #
    # Assignment                                                           #
    # ------------------------------------------------------------------ #

    def _infer_c_type_for_assignment(self, node: Assignment) -> str:
        if node.type_annot:
            return self.type_to_c(node.type_annot)
        # Try to infer from the value
        return self._infer_expr_c_type(node.value)

    def _infer_expr_c_type(self, node: Node) -> str:
        """Quick heuristic C-type inference for declarations."""
        if isinstance(node, IntLiteral):
            return "int"
        if isinstance(node, FloatLiteral):
            return "float"
        if isinstance(node, StringLiteral):
            return "char*"
        if isinstance(node, BoolLiteral):
            return "int"
        if isinstance(node, (SpectFixedLiteral, SpectRangeLiteral, SpectWaveLiteral)):
            return "Specton"
        if isinstance(node, ArrayLiteral):
            return "SpectArray*"
        if isinstance(node, AllocExpr):
            return self.type_to_c(node.type_annot)
        if isinstance(node, CallExpr):
            if isinstance(node.callee, Identifier):
                name = node.callee.name
                # User-defined function — look up recorded return type first
                if name in self._func_return_types:
                    return self._func_return_types[name]
                if name in ("sarray_alloc", "sarray_zeros", "sarray_ones",
                            "sarray_fill", "sarray_random_wave"):
                    return "SpectArray*"
                if name in ("smat_alloc", "smat_zeros", "smat_random_wave",
                            "smat_matmul", "smat_transpose"):
                    return "SpectMatrix*"
                if name in ("zeros", "ones", "random_wave"):
                    # Determine 1-D vs 2-D from the shape argument
                    if node.args:
                        a0 = node.args[0]
                        if isinstance(a0, ArrayLiteral) and len(a0.elements) == 2:
                            return "SpectMatrix*"
                    return "SpectArray*"
                if name == "range":
                    return "int"
        return "Specton"

    def gen_assignment(self, node: Assignment) -> None:
        # ── Indexed assignment: a[i] = v  →  sarray_set(a, i, v)
        #                        m[r][c] = v  →  smat_set(m, r, c, v)
        #                        raw_ptr[i] = v  →  raw_ptr[i] = v  (C-style)
        if isinstance(node.target, IndexExpr):
            obj_node = node.target.obj
            idx      = self.gen_expr(node.target.index)
            val      = self.gen_expr(node.value)

            # Double-index: m[r][c] = v
            if isinstance(obj_node, IndexExpr):
                mat = self.gen_expr(obj_node.obj)
                r   = self.gen_expr(obj_node.index)
                self.emit(f"smat_set({mat}, {r}, {idx}, {val});")
                return

            obj_c    = self.gen_expr(obj_node)
            obj_type = ""
            if isinstance(obj_node, Identifier):
                obj_type = self._var_types.get(obj_node.name, "")

            # Raw C pointer (e.g. Specton*) — use direct C array syntax
            if obj_type.endswith("*") and not obj_type.startswith(
                ("SpectArray", "SpectMatrix", "SpectTensor")
            ):
                self.emit(f"{obj_c}[{idx}] = {val};")
                return

            # SpectArray
            self.emit(f"sarray_set({obj_c}, {idx}, {val});")
            return

        # ── Normal assignment ───────────────────────────────────────────────
        target = self.gen_expr(node.target)

        # Declare only if this is a simple identifier that hasn't been declared
        # yet.  Repeated assignment to the same name is a reassignment in C.
        already_declared = target in self._var_types
        is_decl = isinstance(node.target, Identifier) and not already_declared

        if is_decl:
            c_type = self._infer_c_type_for_assignment(node)

            # Special case: raw_alloc(n) assigned to an element-pointer type
            # (e.g. Specton*) — expand to malloc(n * sizeof(ElementType))
            # so the allocation is correctly sized for the element, not just n bytes.
            if (
                isinstance(node.value, CallExpr) and
                isinstance(node.value.callee, Identifier) and
                node.value.callee.name == "raw_alloc" and
                c_type.endswith("*")
            ):
                elem_type = c_type[:-1].strip()   # e.g. "Specton"
                n_arg = self.gen_expr(node.value.args[0]) if node.value.args else "1"
                val = f"({c_type})malloc((size_t)({n_arg}) * sizeof({elem_type}))"
            else:
                val = self.gen_expr(node.value)

            self.emit(f"{c_type} {target} = {val};")
            # Record type for later use by binary ops / print
            self._var_types[target] = c_type
        else:
            val = self.gen_expr(node.value)
            self.emit(f"{target} = {val};")

    def gen_aug_assignment(self, node: AugAssignment) -> None:
        target = self.gen_expr(node.target)
        val = self.gen_expr(node.value)
        op = node.op  # e.g. "+="
        # For Specton aug-assign we expand to full call
        # (we can't know the type here, so emit a comment + manual form)
        # Simple approach: emit op directly — works for int/float.
        # For spect, users should write x = x + y.
        self.emit(f"{target} {op} {val};")

    # ------------------------------------------------------------------ #
    # Return                                                               #
    # ------------------------------------------------------------------ #

    def gen_return(self, node: ReturnStmt) -> None:
        if node.value is None:
            self.emit("return;")
        else:
            val = self.gen_expr(node.value)
            self.emit(f"return {val};")

    # ------------------------------------------------------------------ #
    # If                                                                   #
    # ------------------------------------------------------------------ #

    def gen_if(self, node: IfStmt) -> None:
        cond = self.gen_expr(node.condition)
        self.emit(f"if ({cond}) {{")
        self.indent()
        self.gen_block(node.then_body)
        self.dedent()
        self.emit("}")

        for elif_cond, elif_body in node.elif_clauses:
            ec = self.gen_expr(elif_cond)
            self.emit(f"else if ({ec}) {{")
            self.indent()
            self.gen_block(elif_body)
            self.dedent()
            self.emit("}")

        if node.else_body is not None:
            self.emit("else {")
            self.indent()
            self.gen_block(node.else_body)
            self.dedent()
            self.emit("}")

    # ------------------------------------------------------------------ #
    # Wave if                                                              #
    # ------------------------------------------------------------------ #

    def gen_wave_if(self, node: WaveIfStmt) -> None:
        subj = self.gen_expr(node.subject)
        peak_var = self.new_temp("peak")
        self.emit("{")
        self.indent()
        self.emit(f"uint8_t {peak_var} = spect_peak({subj});")

        first = True
        for state_val, body in node.at_clauses:
            if first:
                self.emit(f"if ({peak_var} == {state_val}) {{")
                first = False
            else:
                self.emit(f"else if ({peak_var} == {state_val}) {{")
            self.indent()
            self.gen_block(body)
            self.dedent()
            self.emit("}")

        if node.else_body is not None:
            self.emit("else {")
            self.indent()
            self.gen_block(node.else_body)
            self.dedent()
            self.emit("}")

        self.dedent()
        self.emit("}")

    # ------------------------------------------------------------------ #
    # For loop                                                             #
    # ------------------------------------------------------------------ #

    def gen_for(self, node: ForStmt) -> None:
        iterable = node.iterable

        # range(n) or range(a, b) or range(a, b, step)
        if isinstance(iterable, RangeExpr):
            self._gen_for_range(node, iterable)
            return
        if isinstance(iterable, CallExpr) and isinstance(iterable.callee, Identifier):
            if iterable.callee.name == "range":
                # Wrap in RangeExpr-like handling
                args = iterable.args
                var = node.target
                self._var_types[var] = "int"   # loop variable is always int
                if len(args) == 1:
                    stop = self.gen_expr(args[0])
                    self.emit(f"for (int {var} = 0; {var} < {stop}; {var}++) {{")
                elif len(args) == 2:
                    start = self.gen_expr(args[0])
                    stop = self.gen_expr(args[1])
                    self.emit(f"for (int {var} = {start}; {var} < {stop}; {var}++) {{")
                elif len(args) >= 3:
                    start = self.gen_expr(args[0])
                    stop = self.gen_expr(args[1])
                    step = self.gen_expr(args[2])
                    self.emit(f"for (int {var} = {start}; {var} < {stop}; {var} += {step}) {{")
                else:
                    self.emit(f"for (int {node.target} = 0; {node.target} < 0; {node.target}++) {{")
                self.indent()
                self.gen_block(node.body)
                self.dedent()
                self.emit("}")
                return

        # Fallback: iterate over a SpectArray
        arr = self.gen_expr(iterable)
        idx = self.new_temp("i")
        var = node.target
        self.emit(f"for (size_t {idx} = 0; {idx} < {arr}->length; {idx}++) {{")
        self.indent()
        self.emit(f"Specton {var} = sarray_get({arr}, {idx});")
        self.gen_block(node.body)
        self.dedent()
        self.emit("}")

    def _gen_for_range(self, node: ForStmt, rng: RangeExpr) -> None:
        var = node.target
        if rng.start is None:
            start = "0"
        else:
            start = self.gen_expr(rng.start)
        stop = self.gen_expr(rng.stop)
        if rng.step is None:
            self.emit(f"for (int {var} = {start}; {var} < {stop}; {var}++) {{")
        else:
            step = self.gen_expr(rng.step)
            self.emit(f"for (int {var} = {start}; {var} < {stop}; {var} += {step}) {{")
        self.indent()
        self.gen_block(node.body)
        self.dedent()
        self.emit("}")

    # ------------------------------------------------------------------ #
    # Wave for loop                                                        #
    # ------------------------------------------------------------------ #

    def gen_wave_for(self, node: WaveForStmt) -> None:
        subj = self.gen_expr(node.subject)
        sv = node.state_var
        wv = node.weight_var
        self.emit(f"for (int {sv} = 0; {sv} < 10; {sv}++) {{")
        self.indent()
        self.emit(f"float {wv} = spect_weight_at({subj}, (uint8_t){sv});")
        self.emit(f"if ({wv} > 0.0f) {{")
        self.indent()
        self.gen_block(node.body)
        self.dedent()
        self.emit("}")
        self.dedent()
        self.emit("}")

    # ------------------------------------------------------------------ #
    # While                                                                #
    # ------------------------------------------------------------------ #

    def gen_while(self, node: WhileStmt) -> None:
        cond = self.gen_expr(node.condition)
        self.emit(f"while ({cond}) {{")
        self.indent()
        self.gen_block(node.body)
        self.dedent()
        self.emit("}")

    # ------------------------------------------------------------------ #
    # Match                                                                #
    # ------------------------------------------------------------------ #

    def gen_match(self, node: MatchStmt) -> None:
        subj = self.gen_expr(node.subject)
        self.emit("{")
        self.indent()
        first = True
        for case in node.cases:
            pat = case.pattern
            bindings = case.bindings

            if pat == "Fixed":
                kw = "if" if first else "else if"
                self.emit(f"{kw} ({subj}.mode == SPECT_FIXED) {{")
                self.indent()
                if bindings:
                    self.emit(f"uint8_t {bindings[0]} = {subj}.data.fixed_val;")
            elif pat == "Range":
                kw = "if" if first else "else if"
                self.emit(f"{kw} ({subj}.mode == SPECT_RANGE) {{")
                self.indent()
                if len(bindings) >= 1:
                    self.emit(f"uint8_t {bindings[0]} = {subj}.data.range.lo;")
                if len(bindings) >= 2:
                    self.emit(f"uint8_t {bindings[1]} = {subj}.data.range.hi;")
            elif pat == "Wave":
                kw = "if" if first else "else if"
                self.emit(f"{kw} ({subj}.mode == SPECT_WAVE) {{")
                self.indent()
                if bindings:
                    self.emit(f"Specton {bindings[0]} = {subj};")
            else:
                # Wildcard / else
                self.emit("else {")
                self.indent()
                self.gen_block(case.body)
                self.dedent()
                self.emit("}")
                first = False
                continue

            self.gen_block(case.body)
            self.dedent()
            self.emit("}")
            first = False

        self.dedent()
        self.emit("}")

    # ------------------------------------------------------------------ #
    # Free                                                                 #
    # ------------------------------------------------------------------ #

    def gen_free(self, node: FreeStmt) -> None:
        target = self.gen_expr(node.target)
        # Use the runtime free wrappers where possible
        self.emit(f"sarray_free((SpectArray*){target}); /* free */")

    # ------------------------------------------------------------------ #
    # C inline block                                                       #
    # ------------------------------------------------------------------ #

    def gen_c_inline(self, node: CInlineBlock) -> None:
        for line in node.code.split("\n"):
            self.emit_raw(line)

    # ------------------------------------------------------------------ #
    # Expression generation (returns C expression string)                 #
    # ------------------------------------------------------------------ #

    def gen_expr(self, node: Node) -> str:
        if node is None:
            return "NULL"
        if isinstance(node, IntLiteral):
            return self.gen_literal(node)
        if isinstance(node, FloatLiteral):
            return self.gen_literal(node)
        if isinstance(node, StringLiteral):
            return self.gen_literal(node)
        if isinstance(node, BoolLiteral):
            return self.gen_literal(node)
        if isinstance(node, NullLiteral):
            return "NULL"
        if isinstance(node, SpectFixedLiteral):
            return f"spect_fixed({node.value})"
        if isinstance(node, SpectRangeLiteral):
            return self.gen_range_literal(node)
        if isinstance(node, SpectWaveLiteral):
            return self.gen_wave_literal(node)
        if isinstance(node, ArrayLiteral):
            return self.gen_array_literal(node)
        if isinstance(node, Identifier):
            return node.name
        if isinstance(node, BinaryOp):
            return self.gen_binary_op(node)
        if isinstance(node, UnaryOp):
            return self.gen_unary_op(node)
        if isinstance(node, CallExpr):
            return self.gen_call(node)
        if isinstance(node, MethodCall):
            return self.gen_method_call(node)
        if isinstance(node, AttributeExpr):
            return self.gen_attribute(node)
        if isinstance(node, IndexExpr):
            return self.gen_index(node)
        if isinstance(node, AllocExpr):
            return self.gen_alloc(node)
        if isinstance(node, CollapseExpr):
            return self.gen_collapse_expr(node)
        if isinstance(node, SpreadExpr):
            src = self.gen_expr(node.source)
            return src
        if isinstance(node, RangeExpr):
            # Shouldn't appear standalone in an expression context but handle it
            if node.start:
                return self.gen_expr(node.stop)
            return self.gen_expr(node.stop)
        raise CodeGenError(f"Unknown expression node: {type(node).__name__}", node)

    # ------------------------------------------------------------------ #
    # Primitive-type detection helper                                      #
    # ------------------------------------------------------------------ #

    # Methods whose return type is a C float
    _FLOAT_METHODS = frozenset({"entropy", "weight_at", "mean_entropy"})
    # Methods whose return type is a C int / uint8_t
    _INT_METHODS   = frozenset({"collapse", "peak", "observe"})
    # C types that are plain numerics (not Specton)
    _PRIM_C_TYPES  = frozenset({"int", "float", "double", "uint8_t", "size_t",
                                 "long", "unsigned int", "unsigned long"})

    def _is_primitive(self, node: Node) -> bool:
        """Return True if *node* evaluates to a C numeric (int/float),
        not a Specton.  Used to decide whether +/-/</>  should use the C
        operator or the spect_* runtime functions."""
        if isinstance(node, (IntLiteral, FloatLiteral)):
            return True
        if isinstance(node, BoolLiteral):
            return True
        if isinstance(node, Identifier):
            vt = self._var_types.get(node.name, "")
            return vt in self._PRIM_C_TYPES
        if isinstance(node, MethodCall):
            return node.method in self._FLOAT_METHODS | self._INT_METHODS
        if isinstance(node, BinaryOp):
            # A numeric op between two primitives is itself primitive
            return self._is_primitive(node.left) and self._is_primitive(node.right)
        return False

    # ------------------------------------------------------------------ #
    # Binary operators                                                     #
    # ------------------------------------------------------------------ #

    def gen_binary_op(self, node: BinaryOp) -> str:
        op = node.op
        # We must generate L/R *after* checking node types (not before),
        # because gen_expr for wave literals emits helper statements as a
        # side-effect.  Check primitiveness on the AST nodes, then generate.
        prim = self._is_primitive(node.left) or self._is_primitive(node.right)

        L = self.gen_expr(node.left)
        R = self.gen_expr(node.right)

        # Arithmetic — route to Specton runtime or plain C depending on types
        if op == "+":
            return f"({L} + {R})" if prim else f"spect_add({L}, {R})"
        if op == "-":
            return f"({L} - {R})" if prim else f"spect_sub({L}, {R})"
        if op == "*":
            return f"({L} * {R})" if prim else f"spect_mul({L}, {R})"
        if op == "/":
            return f"({L} / {R})" if prim else f"spect_div({L}, {R})"
        if op == "**":
            return f"pow((double){L}, (double){R})"
        if op == "@":
            return f"smat_matmul({L}, {R})"
        if op == "~>":
            return f"spect_collapse({L})"
        if op == "><":
            return f"spect_interfere({L}, {R})"
        if op == "<>":
            return f"spect_resonate({L}, {R})"
        # Comparisons — use C operators for primitives
        if op == "==":
            return f"({L} == {R})" if prim else f"spect_eq({L}, {R})"
        if op == "~=":
            return f"spect_fuzzy_eq({L}, {R}, 0.1f)"
        if op == "!=":
            return f"({L} != {R})" if prim else f"(!spect_eq({L}, {R}))"
        if op == "<":
            return f"({L} < {R})" if prim else f"spect_lt({L}, {R})"
        if op == ">":
            return f"({L} > {R})" if prim else f"spect_gt({L}, {R})"
        if op == "<=":
            return f"({L} <= {R})" if prim else f"(spect_lt({L}, {R}) || spect_eq({L}, {R}))"
        if op == ">=":
            return f"({L} >= {R})" if prim else f"(spect_gt({L}, {R}) || spect_eq({L}, {R}))"
        if op == "and":
            return f"({L} && {R})"
        if op == "or":
            return f"({L} || {R})"
        if op == "not":
            return f"(!{R})"
        if op == "?":
            return f"spect_observe({L})"
        if op == "%":
            return f"({L} % {R})"
        if op == "<~":
            return f"spect_spread({L}, {R})"
        # Fallback
        return f"({L} {op} {R})"

    # ------------------------------------------------------------------ #
    # Unary operators                                                      #
    # ------------------------------------------------------------------ #

    def gen_unary_op(self, node: UnaryOp) -> str:
        operand = self.gen_expr(node.operand)
        op = node.op
        if op == "not":
            return f"(!{operand})"
        if op == "-":
            return f"(-{operand})"
        if op == "~":
            return f"spect_invert({operand})"
        if op == "?":
            return f"spect_observe({operand})"
        return f"({op}{operand})"

    # ------------------------------------------------------------------ #
    # Function calls                                                       #
    # ------------------------------------------------------------------ #

    def gen_call(self, node: CallExpr) -> str:
        if isinstance(node.callee, Identifier):
            name = node.callee.name
            return self._gen_builtin_or_user_call(name, node)
        # Callee is an expression (function pointer, etc.)
        callee = self.gen_expr(node.callee)
        args = ", ".join(self.gen_expr(a) for a in node.args)
        return f"{callee}({args})"

    def _gen_builtin_or_user_call(self, name: str, node: CallExpr) -> str:
        args = node.args

        # print dispatches on argument type
        if name == "print":
            if args:
                a = args[0]
                arg_expr = self.gen_expr(a)
                if isinstance(a, StringLiteral):
                    return f'printf("%s\\n", {arg_expr})'
                if isinstance(a, IntLiteral):
                    return f'printf("%d\\n", {arg_expr})'
                if isinstance(a, FloatLiteral):
                    return f'printf("%f\\n", {arg_expr})'
                if isinstance(a, BoolLiteral):
                    return f'printf("%d\\n", {arg_expr})'
                # Identifier with known primitive type
                if isinstance(a, Identifier):
                    vt = self._var_types.get(a.name, "")
                    if vt in ("float", "double"):
                        return f'printf("%f\\n", {arg_expr})'
                    if vt in ("int", "uint8_t", "size_t"):
                        return f'printf("%d\\n", {arg_expr})'
                # Method calls that return uint8_t (int-like) or float
                if isinstance(a, MethodCall):
                    if a.method in self._INT_METHODS:
                        return f'printf("%d\\n", {arg_expr})'
                    if a.method in self._FLOAT_METHODS:
                        return f'printf("%f\\n", {arg_expr})'
                # BinaryOp that is primitive
                if isinstance(a, BinaryOp) and self._is_primitive(a):
                    # Detect float vs int by checking sub-nodes
                    has_float = (
                        isinstance(a.left,  FloatLiteral) or
                        isinstance(a.right, FloatLiteral) or
                        (isinstance(a.left,  Identifier) and
                         self._var_types.get(a.left.name,  "") in ("float", "double")) or
                        (isinstance(a.right, Identifier) and
                         self._var_types.get(a.right.name, "") in ("float", "double")) or
                        (isinstance(a.left,  MethodCall) and
                         a.left.method  in self._FLOAT_METHODS) or
                        (isinstance(a.right, MethodCall) and
                         a.right.method in self._FLOAT_METHODS)
                    )
                    fmt = "%f" if has_float else "%d"
                    return f'printf("{fmt}\\n", {arg_expr})'
                # Default: treat as Specton
                return f"spect_println({arg_expr})"
            return 'printf("\\n")'

        if name == "range":
            # range() used as a standalone call (unusual but handle it)
            if len(args) == 1:
                stop = self.gen_expr(args[0])
                return f"0 /* range(0,{stop}) */"
            if len(args) >= 2:
                start = self.gen_expr(args[0])
                stop = self.gen_expr(args[1])
                return f"{start} /* range({start},{stop}) */"
            return "0"

        if name == "zeros":
            if args:
                a0 = args[0]
                if isinstance(a0, ArrayLiteral):
                    if len(a0.elements) == 2:
                        r = self.gen_expr(a0.elements[0])
                        c = self.gen_expr(a0.elements[1])
                        return f"smat_zeros({r}, {c})"
                    if len(a0.elements) == 1:
                        n = self.gen_expr(a0.elements[0])
                        return f"sarray_zeros({n})"
                n = self.gen_expr(a0)
                return f"sarray_zeros({n})"
            return "sarray_zeros(0)"

        if name == "ones":
            if args:
                a0 = args[0]
                if isinstance(a0, ArrayLiteral):
                    if len(a0.elements) == 2:
                        r = self.gen_expr(a0.elements[0])
                        c = self.gen_expr(a0.elements[1])
                        return f"smat_zeros({r}, {c}) /* ones */"
                    if len(a0.elements) == 1:
                        n = self.gen_expr(a0.elements[0])
                        return f"sarray_ones({n})"
                n = self.gen_expr(a0)
                return f"sarray_ones({n})"
            return "sarray_ones(0)"

        if name == "random_wave":
            if args:
                a0 = args[0]
                if isinstance(a0, ArrayLiteral):
                    if len(a0.elements) == 2:
                        r = self.gen_expr(a0.elements[0])
                        c = self.gen_expr(a0.elements[1])
                        return f"smat_random_wave({r}, {c})"
                    if len(a0.elements) == 1:
                        n = self.gen_expr(a0.elements[0])
                        return f"sarray_random_wave({n})"
                n = self.gen_expr(a0)
                return f"sarray_random_wave({n})"
            return "sarray_random_wave(0)"

        if name == "sizeof":
            if args:
                if isinstance(args[0], Identifier):
                    c_type = _TYPE_MAP.get(args[0].name, args[0].name)
                    return f"sizeof({c_type})"
            return "sizeof(void*)"

        if name == "len":
            if args:
                a = self.gen_expr(args[0])
                return f"({a}->length)"
            return "0"

        # Fallback: emit as a direct C call
        a_strs = ", ".join(self.gen_expr(a) for a in args)
        return f"{name}({a_strs})"

    # ------------------------------------------------------------------ #
    # Method calls                                                         #
    # ------------------------------------------------------------------ #

    def gen_method_call(self, node: MethodCall) -> str:
        obj = self.gen_expr(node.obj)
        method = node.method
        args = node.args

        # Specton methods
        if method == "collapse":
            return f"spect_collapse({obj})"
        if method == "observe":
            return f"spect_observe({obj})"
        if method == "peak":
            return f"spect_peak({obj})"
        if method == "entropy":
            return f"spect_entropy({obj})"
        if method == "normalize":
            return f"spect_normalize({obj})"
        if method == "amplify":
            f_arg = self.gen_expr(args[0]) if args else "1.0f"
            return f"spect_amplify({obj}, {f_arg})"
        if method == "attenuate":
            f_arg = self.gen_expr(args[0]) if args else "1.0f"
            return f"spect_attenuate({obj}, {f_arg})"
        if method == "invert":
            return f"spect_invert({obj})"
        if method == "to_wave":
            return f"spect_to_wave({obj})"
        if method == "to_fixed":
            return f"spect_to_fixed({obj})"
        if method == "spread":
            y = self.gen_expr(args[0]) if args else "0"
            return f"spect_spread({obj}, {y})"
        if method == "interfere":
            y = self.gen_expr(args[0]) if args else "0"
            return f"spect_interfere({obj}, {y})"
        if method == "resonate":
            y = self.gen_expr(args[0]) if args else "0"
            return f"spect_resonate({obj}, {y})"
        if method == "weight_at":
            s = self.gen_expr(args[0]) if args else "0"
            return f"spect_weight_at({obj}, {s})"
        if method == "print_wave":
            # This is used as a statement, but gen_expr returns an expression.
            # We emit the call and the caller will add ';'.
            return f"spect_print_wave({obj})"
        if method == "print":
            return f"spect_print({obj})"

        # Array/matrix shape
        if method == "shape":
            return f"{obj}->length"

        # states() — used in wave_for, but just return a placeholder
        if method == "states":
            return f"/* {obj}.states() */"

        # batches(n) — stub
        if method == "batches":
            n = self.gen_expr(args[0]) if args else "1"
            return f"/* {obj}.batches({n}) */"

        # dot product
        if method == "dot":
            other = self.gen_expr(args[0]) if args else "NULL"
            return f"sarray_dot({obj}, {other})"

        # Struct method call: Struct_method(obj, args...)
        extra = ", ".join(self.gen_expr(a) for a in args)
        if extra:
            return f"{method}({obj}, {extra})"
        return f"{method}({obj})"

    # ------------------------------------------------------------------ #
    # Attribute access                                                     #
    # ------------------------------------------------------------------ #

    def gen_attribute(self, node: AttributeExpr) -> str:
        obj = self.gen_expr(node.obj)
        return f"{obj}.{node.attr}"

    # ------------------------------------------------------------------ #
    # Index access                                                         #
    # ------------------------------------------------------------------ #

    def gen_index(self, node: IndexExpr) -> str:
        # Double-index: m[r][c]  →  smat_get(m, r, c)
        if isinstance(node.obj, IndexExpr):
            mat = self.gen_expr(node.obj.obj)
            r   = self.gen_expr(node.obj.index)
            c   = self.gen_expr(node.index)
            return f"smat_get({mat}, {r}, {c})"

        obj = self.gen_expr(node.obj)
        idx = self.gen_expr(node.index)

        # Explicit 2-D index via array literal: a[[r, c]]
        if isinstance(node.index, ArrayLiteral) and len(node.index.elements) == 2:
            r = self.gen_expr(node.index.elements[0])
            c = self.gen_expr(node.index.elements[1])
            return f"smat_get({obj}, {r}, {c})"

        # Raw C pointer (Specton*, int*, …) — use C array syntax
        if isinstance(node.obj, Identifier):
            obj_type = self._var_types.get(node.obj.name, "")
            if obj_type.endswith("*") and not obj_type.startswith(
                ("SpectArray", "SpectMatrix", "SpectTensor")
            ):
                return f"{obj}[{idx}]"

        return f"sarray_get({obj}, {idx})"

    # ------------------------------------------------------------------ #
    # Literals                                                             #
    # ------------------------------------------------------------------ #

    def gen_literal(self, node: Node) -> str:
        if isinstance(node, IntLiteral):
            return str(node.value)
        if isinstance(node, FloatLiteral):
            s = repr(node.value)
            if "." not in s and "e" not in s:
                s += ".0"
            return s + "f"
        if isinstance(node, StringLiteral):
            escaped = node.value.replace("\\", "\\\\").replace('"', '\\"').replace("\n", "\\n").replace("\t", "\\t")
            return f'"{escaped}"'
        if isinstance(node, BoolLiteral):
            return "1" if node.value else "0"
        if isinstance(node, NullLiteral):
            return "NULL"
        return "0"

    # ------------------------------------------------------------------ #
    # Wave literal                                                         #
    # ------------------------------------------------------------------ #

    def gen_wave_literal(self, node: SpectWaveLiteral) -> str:
        wave_var = self.new_temp("wave")
        tmp_var = self.new_temp("spect")
        # Build a 10-element float array
        arr = [0.0] * 10
        for state, weight in node.weights.items():
            if 0 <= state <= 9:
                arr[state] = weight
        arr_str = ", ".join(f"{v:.6f}f" for v in arr)
        self.emit(f"float {wave_var}[10] = {{{arr_str}}};")
        if node.auto_normalize:
            self.emit(f"Specton {tmp_var} = spect_wave_normalized({wave_var});")
        else:
            self.emit(f"Specton {tmp_var} = spect_wave({wave_var});")
        return tmp_var

    # ------------------------------------------------------------------ #
    # Range literal                                                        #
    # ------------------------------------------------------------------ #

    def gen_range_literal(self, node: SpectRangeLiteral) -> str:
        return f"spect_range({node.lo}, {node.hi})"

    # ------------------------------------------------------------------ #
    # Array literal                                                        #
    # ------------------------------------------------------------------ #

    def gen_array_literal(self, node: ArrayLiteral) -> str:
        n = len(node.elements)
        arr_var = self.new_temp("arr")
        self.emit(f"SpectArray* {arr_var} = sarray_alloc({n});")
        for i, elem in enumerate(node.elements):
            val = self.gen_expr(elem)
            self.emit(f"sarray_set({arr_var}, {i}, {val});")
        return arr_var

    # ------------------------------------------------------------------ #
    # Alloc expression                                                     #
    # ------------------------------------------------------------------ #

    def gen_alloc(self, node: AllocExpr) -> str:
        if node.type_annot is None:
            return "NULL"
        t = node.type_annot
        name = t.name
        if name in ("SpectArray",):
            # alloc SpectArray[n] — params[0] is the size
            if t.params:
                n = t.params[0].name  # could be an int literal stored as name
                return f"sarray_alloc({n})"
            return "sarray_alloc(0)"
        if name in ("SpectMatrix",):
            if len(t.params) >= 2:
                r = t.params[0].name
                c = t.params[1].name
                return f"smat_alloc({r}, {c})"
            return "smat_alloc(0, 0)"
        # Generic malloc
        c_type = self.type_to_c(t)
        return f"({c_type})malloc(sizeof(*({c_type})0))"

    # ------------------------------------------------------------------ #
    # Collapse expression                                                  #
    # ------------------------------------------------------------------ #

    def gen_collapse_expr(self, node: CollapseExpr) -> str:
        src = self.gen_expr(node.source)
        return f"spect_collapse({src})"

    # ------------------------------------------------------------------ #
    # Type mapping                                                         #
    # ------------------------------------------------------------------ #

    def type_to_c(self, t: Optional[TypeAnnot]) -> str:
        if t is None:
            return "Specton"
        name = t.name
        if t.is_pointer:
            inner = _TYPE_MAP.get(name, name)
            return f"{inner}*"
        return _TYPE_MAP.get(name, name)
