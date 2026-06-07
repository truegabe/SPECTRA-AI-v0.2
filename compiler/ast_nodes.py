from dataclasses import dataclass, field
from typing import Any, List, Optional, Dict, Tuple


@dataclass
class Node:
    """Base AST node"""
    line: int = 0
    col: int = 0


@dataclass
class Program(Node):
    body: List[Node] = field(default_factory=list)


@dataclass
class ImportStmt(Node):
    module: str = ""           # e.g. "spectra.neural"
    alias: Optional[str] = None
    names: List[str] = field(default_factory=list)  # for 'from x import a,b'
    is_from: bool = False


@dataclass
class FuncDef(Node):
    name: str = ""
    params: List['Param'] = field(default_factory=list)
    return_type: Optional['TypeAnnot'] = None
    body: List[Node] = field(default_factory=list)
    decorators: List[str] = field(default_factory=list)
    is_method: bool = False
    type_params: List[str] = field(default_factory=list)  # for generic func<T>


@dataclass
class Param(Node):
    name: str = ""
    type_annot: Optional['TypeAnnot'] = None
    default: Optional[Node] = None


@dataclass
class TypeAnnot(Node):
    name: str = ""                        # e.g. "spect", "SpectMatrix", "int"
    params: List['TypeAnnot'] = field(default_factory=list)  # e.g. [256, 256] for SpectMatrix[256,256]
    is_pointer: bool = False              # for *type


@dataclass
class StructDef(Node):
    name: str = ""
    fields: List['FieldDef'] = field(default_factory=list)
    methods: List[FuncDef] = field(default_factory=list)


@dataclass
class FieldDef(Node):
    name: str = ""
    type_annot: Optional[TypeAnnot] = None
    default: Optional[Node] = None


@dataclass
class Block(Node):
    stmts: List[Node] = field(default_factory=list)


@dataclass
class Assignment(Node):
    target: Node = None
    value: Node = None
    type_annot: Optional[TypeAnnot] = None   # for x: spect = ...


@dataclass
class AugAssignment(Node):
    target: Node = None
    op: str = ""     # +=, -=, *=, etc.
    value: Node = None


@dataclass
class ReturnStmt(Node):
    value: Optional[Node] = None


@dataclass
class IfStmt(Node):
    condition: Node = None
    then_body: List[Node] = field(default_factory=list)
    elif_clauses: List[Tuple[Node, List[Node]]] = field(default_factory=list)
    else_body: Optional[List[Node]] = None


@dataclass
class WaveIfStmt(Node):
    subject: Node = None
    at_clauses: List[Tuple[int, List[Node]]] = field(default_factory=list)   # (state_value, body)
    else_body: Optional[List[Node]] = None


@dataclass
class ForStmt(Node):
    target: str = ""
    iterable: Node = None
    body: List[Node] = field(default_factory=list)


@dataclass
class WaveForStmt(Node):
    state_var: str = ""
    weight_var: str = ""
    subject: Node = None
    body: List[Node] = field(default_factory=list)


@dataclass
class WhileStmt(Node):
    condition: Node = None
    body: List[Node] = field(default_factory=list)


@dataclass
class MatchStmt(Node):
    subject: Node = None
    cases: List['MatchCase'] = field(default_factory=list)


@dataclass
class MatchCase(Node):
    pattern: str = ""      # "Fixed", "Range", "Wave"
    bindings: List[str] = field(default_factory=list)
    body: List[Node] = field(default_factory=list)


@dataclass
class ExprStmt(Node):
    expr: Node = None


@dataclass
class BinaryOp(Node):
    left: Node = None
    op: str = ""
    right: Node = None


@dataclass
class UnaryOp(Node):
    op: str = ""
    operand: Node = None


@dataclass
class CallExpr(Node):
    callee: Node = None
    args: List[Node] = field(default_factory=list)
    kwargs: Dict[str, Node] = field(default_factory=dict)


@dataclass
class IndexExpr(Node):
    obj: Node = None
    index: Node = None      # or List[Node] for multi-dim


@dataclass
class AttributeExpr(Node):
    obj: Node = None
    attr: str = ""


@dataclass
class MethodCall(Node):
    obj: Node = None
    method: str = ""
    args: List[Node] = field(default_factory=list)


@dataclass
class Identifier(Node):
    name: str = ""


@dataclass
class IntLiteral(Node):
    value: int = 0


@dataclass
class FloatLiteral(Node):
    value: float = 0.0


@dataclass
class StringLiteral(Node):
    value: str = ""


@dataclass
class BoolLiteral(Node):
    value: bool = False


@dataclass
class NullLiteral(Node):
    pass


@dataclass
class SpectFixedLiteral(Node):
    value: int = 0    # 0–9


@dataclass
class SpectRangeLiteral(Node):
    lo: int = 0
    hi: int = 9


@dataclass
class SpectWaveLiteral(Node):
    weights: Dict[int, float] = field(default_factory=dict)   # {state: weight}
    auto_normalize: bool = True


@dataclass
class ArrayLiteral(Node):
    elements: List[Node] = field(default_factory=list)


@dataclass
class AllocExpr(Node):
    type_annot: TypeAnnot = None


@dataclass
class FreeStmt(Node):
    target: Node = None


@dataclass
class CInlineBlock(Node):
    code: str = ""    # raw C code string


@dataclass
class CollapseExpr(Node):    # x ~> y
    source: Node = None
    target: Optional[Node] = None


@dataclass
class SpreadExpr(Node):      # x <~ y
    source: Node = None
    target: Optional[Node] = None


@dataclass
class RangeExpr(Node):       # range(start, stop) or range(stop)
    start: Optional[Node] = None
    stop: Node = None
    step: Optional[Node] = None


# ── QFV / Prediction nodes ────────────────────────────────────────────────────

@dataclass
class VarAssignment(Node):
    """var x = 5.0  — explicit scalar (non-super) variable declaration."""
    name: str = ""
    value: Node = None


@dataclass
class SuperAssignment(Node):
    """super x = gaussian(center: 0.8, spread: 0.05)  — probabilistic variable."""
    name: str = ""
    value: Node = None    # CallExpr for gaussian/uniform/discrete


@dataclass
class PredictBlock(Node):
    """
    predict 5 seconds, step 0.05:
        body statements
    """
    duration: float = 0.0       # total prediction horizon in seconds
    step: float = 0.1           # timestep in seconds
    body: List[Node] = field(default_factory=list)   # physics statements


@dataclass
class ShowStmt(Node):
    """show pos_x, pos_y  — render probability cloud for named variables."""
    variables: List[str] = field(default_factory=list)
    save_prefix: Optional[str] = None   # optional: show pos_x, pos_y as "ball"


@dataclass
class MeasureExpr(Node):
    """measure(pos, mode: most_likely)  — collapse to a single value."""
    subject: Node = None
    mode: str = "most_likely"    # "most_likely" | "sample" | "distribution"


# ── Multi-object / Behavior nodes ─────────────────────────────────────────────

@dataclass
class DimensionGroupNode(Node):
    """
    One dimension group inside an object block:
        kinematic: pos_x = 100.0, pos_y = 50.0, vel_x = 200.0
    group_type is the group name string ("kinematic", "state", "intent", …).
    vars is a list of (var_name, value_expr) pairs.
    """
    group_type: str = ""
    vars: list = field(default_factory=list)   # List[Tuple[str, Node]]


@dataclass
class ObjectDef(Node):
    """
    object Name:
        dimensions:
            kinematic: pos_x = 100.0, pos_y = 50.0, vel_x = 180.0
            state:     bounce_coeff = gaussian(center: 0.75, spread: 0.08)
            intent:    direction = discrete(forward: 0.6, left: 0.2, right: 0.2)
        predict 3 seconds, step 0.05:
            ...physics body...
    """
    name: str = ""
    dimension_groups: list = field(default_factory=list)  # List[DimensionGroupNode]
    predict_block: Optional["PredictBlock"] = None


@dataclass
class ObserveStmt(Node):
    """
    observe ObjectName var = value, var = value spread N
    Fuses a sensor measurement into the named object's particle weights.
    """
    object_name: str = ""
    measurements: dict = field(default_factory=dict)   # {var_name: Node (expr)}
    spread: float = 5.0
