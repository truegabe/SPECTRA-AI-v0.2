"""
QFV Prediction Interpreter for SPECTRA.

Walks a parsed AST and executes it through the particle filter engine.
Handles:
  - var x = 5.0              → scalar float
  - super x = gaussian(...)  → probability distribution (sampled into N particles)
  - predict N seconds, step M → particle filter propagation
  - show var1, var2          → cloud visualization + JSON output

Physics bodies inside predict blocks are evaluated with numpy arrays:
  every variable is an ndarray[N_PARTICLES] so all arithmetic is automatically
  vectorized across the entire particle population.
"""

import os
import sys
import numpy as np
from typing import Any, Dict, List, Optional, Tuple

# Make sure parent dir is on path so prediction module is importable.
_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if _ROOT not in sys.path:
    sys.path.insert(0, _ROOT)

from prediction.distributions import Gaussian, Uniform, Discrete, gaussian, uniform, discrete
from prediction.particle_filter import ParticleState
from prediction.predict import predict as run_predict, PredictResult
from prediction.output import print_cloud_summary, plot_cloud, plot_timeline, show as show_json

from compiler.ast_nodes import (
    Node, Program,
    VarAssignment, SuperAssignment, PredictBlock, ShowStmt, MeasureExpr,
    ObjectDef, DimensionGroupNode, ObserveStmt,
    Assignment, AugAssignment, ExprStmt,
    IfStmt, ForStmt, WhileStmt,
    BinaryOp, UnaryOp, CallExpr, MethodCall, AttributeExpr, IndexExpr,
    Identifier, IntLiteral, FloatLiteral, StringLiteral, BoolLiteral, NullLiteral,
    FuncDef, ReturnStmt, ImportStmt,
    SpectWaveLiteral, SpectRangeLiteral, SpectFixedLiteral,
    ArrayLiteral,
)
from prediction.schema import ObjectSchema, BehaviorObject
from prediction.multi_predict import MultiObjectPredictor


N_PARTICLES = 10_000   # default; override via predict_interp.N_PARTICLES


class InterpError(Exception):
    def __init__(self, msg: str, line: int = 0):
        super().__init__(f"Prediction interpreter error at line {line}: {msg}")


# ---------------------------------------------------------------------------
# Distribution factory: evaluates gaussian(...) / uniform(...) / discrete(...)
# calls from the AST and returns Python distribution objects.
# ---------------------------------------------------------------------------

_DIST_FACTORIES = {"gaussian", "uniform", "discrete"}


def _eval_distribution(call: CallExpr) -> Any:
    """
    Evaluate a distribution constructor call and return a distribution object.
    Supports both positional and keyword arguments:
        gaussian(0.8, 0.05)
        gaussian(center=0.8, spread=0.05)
        gaussian(center: 0.8, spread: 0.05)   (QLang colon-style → parsed as kwargs)
    """
    name = call.callee.name if isinstance(call.callee, Identifier) else None

    def _lit(node):
        if isinstance(node, FloatLiteral): return node.value
        if isinstance(node, IntLiteral):   return float(node.value)
        raise InterpError(f"Expected numeric literal in distribution call, got {type(node).__name__}")

    if name == "gaussian":
        kw = {k: _lit(v) for k, v in call.kwargs.items()}
        pos = [_lit(a) for a in call.args]
        center = kw.get("center", pos[0] if pos else 0.0)
        spread = kw.get("spread", pos[1] if len(pos) > 1 else 1.0)
        return gaussian(center, spread)

    if name == "uniform":
        kw = {k: _lit(v) for k, v in call.kwargs.items()}
        pos = [_lit(a) for a in call.args]
        lo = kw.get("min", pos[0] if pos else 0.0)
        hi = kw.get("max", pos[1] if len(pos) > 1 else 1.0)
        return uniform(lo, hi)

    if name == "discrete":
        # discrete({moving: 0.7, stopping: 0.2, reversing: 0.1})
        if call.args and isinstance(call.args[0], ArrayLiteral):
            raise InterpError("discrete() expects a dict literal, not an array")
        # Kwargs become the state dict
        kw = {k: _lit(v) for k, v in call.kwargs.items()}
        return discrete(kw)

    raise InterpError(f"Unknown distribution: '{name}'")


# ---------------------------------------------------------------------------
# Physics body evaluator — runs inside a predict block
# ---------------------------------------------------------------------------

class PhysicsEval:
    """
    Evaluates the body of a predict block on numpy arrays.

    All variables in self.state are ndarray[N].  Arithmetic ops (+, -, *, /)
    are handled by numpy broadcasting so the entire particle population is
    updated in one vectorized call per statement.

    if-statements are handled by computing a boolean mask and using np.where
    to apply the then-branch only to particles where the condition holds.
    """

    def __init__(
        self,
        particle_vars: Dict[str, np.ndarray],
        dt: float,
        label_maps: Optional[Dict[str, Dict[str, float]]] = None,
    ):
        # Work on copies so the caller's arrays are not mutated mid-step
        self.state: Dict[str, np.ndarray] = {k: v.copy() for k, v in particle_vars.items()}
        self.dt = dt
        self.n = len(next(iter(particle_vars.values())))
        # label_maps: {var_name: {string_label: float_index}}
        # Used to resolve `if intent == "crossing":` comparisons
        self.label_maps: Dict[str, Dict[str, float]] = label_maps or {}

    # ── Statement execution ──────────────────────────────────────────────────

    def exec_stmts(self, stmts: List[Node]) -> None:
        for stmt in stmts:
            self.exec_stmt(stmt)

    def exec_stmt(self, stmt: Node) -> None:
        if isinstance(stmt, Assignment):
            val = self._broadcast(self.eval(stmt.value))
            if isinstance(stmt.target, Identifier):
                self.state[stmt.target.name] = val
        elif isinstance(stmt, AugAssignment):
            if isinstance(stmt.target, Identifier):
                name = stmt.target.name
                cur = self.state.get(name, np.zeros(self.n))
                rhs = self._broadcast(self.eval(stmt.value))
                if stmt.op == "+=":   self.state[name] = cur + rhs
                elif stmt.op == "-=": self.state[name] = cur - rhs
                elif stmt.op == "*=": self.state[name] = cur * rhs
        elif isinstance(stmt, IfStmt):
            self._exec_if(stmt)
        elif isinstance(stmt, ExprStmt):
            pass   # expression-only statements ignored in physics body
        elif isinstance(stmt, VarAssignment):
            self.state[stmt.name] = self._broadcast(self.eval(stmt.value))
        # Everything else (import, func, struct…) is silently ignored inside
        # a predict block body.

    def _exec_if(self, stmt: IfStmt) -> None:
        """Vectorized if: apply then-branch only to particles where mask is True."""
        mask = self._to_bool_array(self.eval(stmt.condition))

        # Snapshot state before the branch
        pre = {k: v.copy() for k, v in self.state.items()}

        # Execute then-body (modifies self.state)
        self.exec_stmts(stmt.then_body)
        then_state = {k: v.copy() for k, v in self.state.items()}

        # Reset and check elif / else
        self.state = {k: v.copy() for k, v in pre.items()}
        alt_state: Optional[Dict[str, np.ndarray]] = None

        if stmt.elif_clauses:
            # First elif only (extend later if needed)
            elif_cond, elif_body = stmt.elif_clauses[0]
            elif_mask = self._to_bool_array(self.eval(elif_cond))
            self.exec_stmts(elif_body)
            alt_state = {k: v.copy() for k, v in self.state.items()}
            self.state = {k: v.copy() for k, v in pre.items()}
            # Merge: mask → then, elif_mask & ~mask → alt, else → pre
            for k in set(list(pre) + list(then_state) + list(alt_state)):
                base   = pre.get(k,       np.zeros(self.n))
                branch = then_state.get(k, base)
                alt    = alt_state.get(k,  base)
                self.state[k] = np.where(mask, branch, np.where(elif_mask, alt, base))
            return

        if stmt.else_body:
            self.exec_stmts(stmt.else_body)
            else_state = {k: v.copy() for k, v in self.state.items()}
            self.state = {k: v.copy() for k, v in pre.items()}
            for k in set(list(pre) + list(then_state) + list(else_state)):
                base   = pre.get(k,        np.zeros(self.n))
                branch = then_state.get(k, base)
                els    = else_state.get(k, base)
                self.state[k] = np.where(mask, branch, els)
            return

        # No elif / else — apply mask against pre-state
        for k in set(list(pre) + list(then_state)):
            base   = pre.get(k,        np.zeros(self.n))
            branch = then_state.get(k, base)
            self.state[k] = np.where(mask, branch, base)

    # ── Expression evaluation ────────────────────────────────────────────────

    def eval(self, expr: Node) -> Any:
        """Evaluate an expression, returning a scalar or ndarray."""
        if isinstance(expr, FloatLiteral):
            return expr.value
        if isinstance(expr, IntLiteral):
            return float(expr.value)
        if isinstance(expr, BoolLiteral):
            return expr.value
        if isinstance(expr, StringLiteral):
            return expr.value
        if isinstance(expr, NullLiteral):
            return 0.0

        if isinstance(expr, Identifier):
            name = expr.name
            if name == "dt":
                return self.dt
            if name in self.state:
                return self.state[name]
            # Unknown identifier — return 0 with a warning
            return 0.0

        if isinstance(expr, UnaryOp):
            operand = self.eval(expr.operand)
            if expr.op == "-":  return -operand
            if expr.op == "not": return ~operand if isinstance(operand, np.ndarray) else not operand
            return operand

        if isinstance(expr, BinaryOp):
            return self._eval_binop(expr)

        if isinstance(expr, CallExpr):
            return self._eval_call(expr)

        # Fallback
        return 0.0

    def _eval_binop(self, expr: BinaryOp) -> Any:
        # ── Discrete label comparisons ──────────────────────────────────────
        # Handle `intent_var == "label"` and `"label" == intent_var`
        # by converting the string label to its float index before comparing.
        if isinstance(expr.right, StringLiteral) and isinstance(expr.left, Identifier):
            var_name = expr.left.name
            label    = expr.right.value
            if var_name in self.label_maps and label in self.label_maps[var_name]:
                lhs = self.eval(expr.left)
                rhs = self.label_maps[var_name][label]
                if expr.op == "==": return lhs == rhs
                if expr.op == "!=": return lhs != rhs
        if isinstance(expr.left, StringLiteral) and isinstance(expr.right, Identifier):
            var_name = expr.right.name
            label    = expr.left.value
            if var_name in self.label_maps and label in self.label_maps[var_name]:
                rhs = self.eval(expr.right)
                lhs = self.label_maps[var_name][label]
                if expr.op == "==": return rhs == lhs
                if expr.op == "!=": return rhs != lhs

        l = self.eval(expr.left)
        r = self.eval(expr.right)
        op = expr.op
        if op == "+":  return l + r
        if op == "-":  return l - r
        if op == "*":  return l * r
        if op == "/":  return l / r
        if op == "**": return l ** r
        if op == "%":  return l % r
        if op == "<":  return l < r
        if op == ">":  return l > r
        if op == "<=": return l <= r
        if op == ">=": return l >= r
        if op == "==": return l == r
        if op == "!=": return l != r
        if op == "and": return l & r
        if op == "or":  return l | r
        return 0.0

    def _eval_call(self, expr: CallExpr) -> Any:
        """Built-in math functions usable inside predict bodies."""
        if not isinstance(expr.callee, Identifier):
            return 0.0
        name = expr.callee.name
        args = [self.eval(a) for a in expr.args]
        math_fns = {
            "abs": np.abs, "sqrt": np.sqrt, "sin": np.sin, "cos": np.cos,
            "tan": np.tan, "exp": np.exp, "log": np.log, "floor": np.floor,
            "ceil": np.ceil, "round": np.round, "min": np.minimum, "max": np.maximum,
        }
        if name in math_fns:
            return math_fns[name](*args)
        return 0.0

    # ── Helpers ──────────────────────────────────────────────────────────────

    def _broadcast(self, val: Any) -> np.ndarray:
        if isinstance(val, np.ndarray):
            return val
        return np.full(self.n, float(val))

    def _to_bool_array(self, val: Any) -> np.ndarray:
        if isinstance(val, np.ndarray):
            return val.astype(bool)
        return np.full(self.n, bool(val))


# ---------------------------------------------------------------------------
# Top-level interpreter
# ---------------------------------------------------------------------------

class PredictInterpreter:
    """
    Walks a parsed SPECTRA/QLang AST and executes the QFV prediction pipeline.

    State:
        scalars   — plain Python float values (from var / plain assignments)
        supers    — distribution objects (from super)
        result    — the last PredictResult (from predict block)
    """

    def __init__(self, n_particles: int = N_PARTICLES, output_dir: str = "."):
        self.n = n_particles
        self.output_dir = output_dir
        self.scalars: Dict[str, float] = {}
        self.supers: Dict[str, Any] = {}      # name → Gaussian | Uniform | Discrete
        self.result: Optional[PredictResult] = None
        self.user_fns: Dict[str, FuncDef] = {}
        self.objects: Dict[str, BehaviorObject] = {}  # name → BehaviorObject

    # ── Program execution ────────────────────────────────────────────────────

    def run(self, program: Program) -> None:
        for node in program.body:
            self._exec_top(node)

    def _exec_top(self, node: Node) -> None:
        if isinstance(node, ImportStmt):
            pass   # imports are handled by the prediction engine itself

        elif isinstance(node, FuncDef):
            self.user_fns[node.name] = node

        elif isinstance(node, VarAssignment):
            self.scalars[node.name] = self._eval_scalar(node.value)

        elif isinstance(node, SuperAssignment):
            dist = self._eval_dist(node.value)
            self.supers[node.name] = dist

        elif isinstance(node, Assignment):
            # Plain assignment at top level — treat as scalar
            if isinstance(node.target, Identifier):
                self.scalars[node.target.name] = self._eval_scalar(node.value)

        elif isinstance(node, PredictBlock):
            self._run_predict(node)

        elif isinstance(node, ShowStmt):
            self._run_show(node)

        elif isinstance(node, ObjectDef):
            self._run_object_def(node)

        elif isinstance(node, ObserveStmt):
            self._run_observe(node)

        elif isinstance(node, ExprStmt):
            pass   # top-level expression statements ignored

    # ── Predict block ────────────────────────────────────────────────────────

    def _run_predict(self, node: PredictBlock) -> None:
        # Build the particle state: scalars → fixed arrays, supers → sampled
        state = ParticleState(self.n)
        for name, val in self.scalars.items():
            state.set(name, val)
        for name, dist in self.supers.items():
            state.set(name, dist)

        def physics_fn(vars: Dict[str, np.ndarray], step: float) -> Dict[str, np.ndarray]:
            evaluator = PhysicsEval(vars, step, label_maps={})
            evaluator.exec_stmts(node.body)
            return evaluator.state

        # Small process noise proportional to step size (keeps cloud realistic)
        def noise_fn(vars: Dict[str, np.ndarray], step: float) -> Dict[str, np.ndarray]:
            out = dict(vars)
            for name in self.scalars:   # add noise only to regular variables
                if name in out:
                    out[name] = out[name] + np.random.normal(0, 0.005 * step, self.n)
            return out

        print(f"[predict] Running particle filter: {self.n:,} particles × "
              f"{round(node.duration / node.step)} steps …")

        self.result = run_predict(
            duration=node.duration,
            step=node.step,
            state=state,
            physics_fn=physics_fn,
            noise_fn=noise_fn,
            output_vars=list(self.scalars.keys()),
        )
        print(f"[predict] {self.result.summary()}")

    # ── Show statement ───────────────────────────────────────────────────────

    def _run_show(self, node: ShowStmt) -> None:
        variables = list(node.variables or [])
        prefix    = node.save_prefix or "prediction"
        result    = self.result

        # ── Object show: `show Ball as "ball"` or `show Ball, pos_x, pos_y` ──
        if variables and variables[0] in self.objects:
            obj_name  = variables[0]
            obj       = self.objects[obj_name]
            result    = obj.result
            variables = variables[1:] or obj.schema.kinematic_vars()
            prefix    = node.save_prefix or obj_name.lower()

        if result is None:
            print("[show] No prediction result yet — run a predict block first.")
            return

        # Warn about variables that weren't tracked
        missing = [v for v in variables if v not in result.clouds]
        if missing:
            import warnings
            warnings.warn(
                f"[show] Variable(s) {missing} not found in prediction result. "
                f"Available: {list(result.clouds.keys())}. "
                f"Note: 'super' / intent variables may not be in the cloud by default."
            )
        variables = [v for v in variables if v in result.clouds]
        if not variables:
            print("[show] Nothing to show — no valid variables in result.")
            return

        print(f"\n[show] Probability cloud for: {', '.join(variables)}")
        print()
        print_cloud_summary(result, variables)
        print()

        # Save JSON cloud
        json_path = os.path.join(self.output_dir, f"{prefix}_cloud.json")
        show_json(result, variables, output_file=json_path)
        print(f"[show] Cloud JSON -> {json_path}")

        # 2D scatter if exactly two variables
        if len(variables) == 2:
            png_path = os.path.join(self.output_dir, f"{prefix}_cloud.png")
            plot_cloud(
                result, variables[0], variables[1],
                title=f"Probability Cloud — {variables[0]} vs {variables[1]} (color = time)",
                save_path=png_path,
            )

        # Timeline for every variable
        for var in variables:
            tl_path = os.path.join(self.output_dir, f"{prefix}_{var}_timeline.png")
            plot_timeline(
                result, var,
                title=f"{var} — predicted trajectory + uncertainty",
                save_path=tl_path,
            )

    # ── Object definition ────────────────────────────────────────────────────

    def _run_object_def(self, node: ObjectDef) -> None:
        schema = ObjectSchema(node.name)

        # ── Dimensions ───────────────────────────────────────────────────────
        for group_node in node.dimension_groups:
            for var_name, value_expr in group_node.vars:
                if (
                    isinstance(value_expr, CallExpr)
                    and isinstance(value_expr.callee, Identifier)
                    and value_expr.callee.name in _DIST_FACTORIES
                ):
                    dist = _eval_distribution(value_expr)
                    schema.add_dimension(var_name, group_node.group_type, dist)
                else:
                    scalar = self._eval_scalar(value_expr)
                    schema.add_dimension(var_name, group_node.group_type, scalar)

        # ── Physics ──────────────────────────────────────────────────────────
        if node.predict_block is not None:
            lmaps      = schema.label_maps()
            pred_node  = node.predict_block

            def _physics(vars, dt, _n=pred_node, _lm=lmaps):
                ev = PhysicsEval(vars, dt, label_maps=_lm)
                ev.exec_stmts(_n.body)
                return ev.state

            def _noise(vars, dt):
                out = dict(vars)
                for name, spec in schema.dimensions.items():
                    if spec.group == "kinematic" and name in out:
                        out[name] = out[name] + np.random.normal(0, 0.002 * dt, self.n)
                return out

            schema.set_physics(_physics, _noise)

        # ── Instantiate ──────────────────────────────────────────────────────
        obj = BehaviorObject(schema, self.n, object_id=node.name)
        self.objects[node.name] = obj
        print(f"[object] '{node.name}' — {len(schema.dimensions)} dimensions: "
              f"{', '.join(schema.dimensions)}")

        # ── Run predict (if there's a physics block) ──────────────────────
        if node.predict_block is not None:
            predictor = MultiObjectPredictor(max_workers=1)
            predictor.register(obj)
            results = predictor.predict_all(
                duration=node.predict_block.duration,
                step=node.predict_block.step,
            )
            predictor.shutdown(wait=True)
            if node.name in results:
                obj.result = results[node.name]
                print(f"[object] {obj.result.summary()}")

    # ── Observe statement ────────────────────────────────────────────────────

    def _run_observe(self, node: ObserveStmt) -> None:
        obj = self.objects.get(node.object_name)
        if obj is None:
            print(f"[observe] Unknown object '{node.object_name}'. "
                  f"Available: {list(self.objects)}")
            return
        measurements = {k: self._eval_scalar(v) for k, v in node.measurements.items()}
        obj.observe(measurements, spread=node.spread)
        print(f"[observe] {node.object_name}: {measurements}  spread={node.spread}")

    # ── Scalar evaluator (for non-particle context) ──────────────────────────

    def _eval_scalar(self, expr: Node) -> float:
        if isinstance(expr, FloatLiteral): return expr.value
        if isinstance(expr, IntLiteral):   return float(expr.value)
        if isinstance(expr, BoolLiteral):  return float(expr.value)
        if isinstance(expr, UnaryOp) and expr.op == "-":
            return -self._eval_scalar(expr.operand)
        if isinstance(expr, BinaryOp):
            l = self._eval_scalar(expr.left)
            r = self._eval_scalar(expr.right)
            return {"+": l+r, "-": l-r, "*": l*r, "/": l/r}.get(expr.op, 0.0)
        if isinstance(expr, Identifier):
            return self.scalars.get(expr.name, 0.0)
        return 0.0

    def _eval_dist(self, expr: Node) -> Any:
        """Evaluate a distribution constructor call."""
        if isinstance(expr, CallExpr) and isinstance(expr.callee, Identifier):
            if expr.callee.name in _DIST_FACTORIES:
                return _eval_distribution(expr)
        raise InterpError(f"Expected a distribution call (gaussian/uniform/discrete)", expr.line)
