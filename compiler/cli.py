#!/usr/bin/env python3
"""
SPECTRA compiler CLI

Usage:
  spectra run <file.sp>           compile and run
  spectra build <file.sp>         compile to binary
  spectra build <file.sp> -o out  compile with output name
  spectra check <file.sp>         type-check only
  spectra tokens <file.sp>        dump token stream (debug)
  spectra ast <file.sp>           dump AST (debug)
  spectra emit <file.sp>          dump generated C code
"""

import sys
import os
import subprocess
import tempfile
import argparse
from pathlib import Path

# Adjust path so we can import compiler modules regardless of where
# the CLI is invoked from.
sys.path.insert(0, str(Path(__file__).parent.parent))

from compiler.lexer import Lexer, LexerError
from compiler.parser import Parser, ParseError
from compiler.semantic import SemanticAnalyzer, SemanticError
from compiler.codegen import CodeGen, CodeGenError


# ---------------------------------------------------------------------------
# Core pipeline
# ---------------------------------------------------------------------------

def compile_file(source_path: str) -> str:
    """Read a .sp file, run the full pipeline, and return C source code."""
    try:
        with open(source_path, 'r', encoding='utf-8') as f:
            source = f.read()
    except OSError as e:
        print(f"[SPECTRA] Cannot read file '{source_path}': {e}", file=sys.stderr)
        sys.exit(1)

    # ---- Lexer ----
    lexer = Lexer(source)
    try:
        tokens = lexer.tokenize()
    except LexerError as e:
        print(f"[SPECTRA] Lex error: {e}", file=sys.stderr)
        sys.exit(1)

    # ---- Parser ----
    parser = Parser(tokens)
    try:
        ast = parser.parse()
    except ParseError as e:
        print(f"[SPECTRA] Parse error: {e}", file=sys.stderr)
        sys.exit(1)

    # ---- Semantic analysis ----
    sem = SemanticAnalyzer()
    sem.analyze(ast)
    if sem.errors:
        for err in sem.errors:
            print(f"[SPECTRA] {err}", file=sys.stderr)
        # Best-effort: continue to code generation even if there are semantic
        # warnings/errors so the user can see the generated C.

    # ---- Code generation ----
    gen = CodeGen()
    try:
        c_code = gen.generate(ast)
    except CodeGenError as e:
        print(f"[SPECTRA] CodeGen error: {e}", file=sys.stderr)
        sys.exit(1)

    return c_code


# ---------------------------------------------------------------------------
# Compiler discovery
# ---------------------------------------------------------------------------

def find_compiler() -> str:
    """Return the name of the first C compiler found on PATH."""
    for cc in ("gcc", "clang", "cc"):
        try:
            subprocess.run(
                [cc, "--version"],
                capture_output=True,
                check=True,
            )
            return cc
        except (subprocess.CalledProcessError, FileNotFoundError):
            continue
    print(
        "[SPECTRA] No C compiler found. "
        "Install GCC (via MSYS2/MinGW on Windows) or Clang.",
        file=sys.stderr,
    )
    sys.exit(1)


# ---------------------------------------------------------------------------
# Build helper
# ---------------------------------------------------------------------------

def build(source_path: str, output_path: str) -> bool:
    """Compile a .sp source file to a native binary.

    Returns True on success, False on failure.
    """
    c_code = compile_file(source_path)

    runtime_dir = Path(__file__).parent.parent / "runtime"
    cc = find_compiler()

    # Write generated C to a temporary file.
    tmp_c: Optional[str] = None
    try:
        with tempfile.NamedTemporaryFile(
            suffix=".c", mode="w", encoding="utf-8", delete=False
        ) as f:
            f.write(c_code)
            tmp_c = f.name

        runtime_sources = [
            str(runtime_dir / "specton.c"),
            str(runtime_dir / "tensor.c"),
            str(runtime_dir / "memory.c"),
        ]

        cmd = (
            [cc, tmp_c]
            + runtime_sources
            + [
                "-o", output_path,
                f"-I{runtime_dir}",
                "-lm",
                "-lpthread",
                "-O2",
                "-std=c99",
            ]
        )

        result = subprocess.run(cmd, capture_output=True, text=True)
        if result.returncode != 0:
            print(f"[SPECTRA] Compile error:\n{result.stderr}", file=sys.stderr)
            return False
        return True

    except Exception as e:
        print(f"[SPECTRA] Build failed: {e}", file=sys.stderr)
        return False

    finally:
        if tmp_c and os.path.exists(tmp_c):
            os.unlink(tmp_c)


# ---------------------------------------------------------------------------
# Sub-command implementations
# ---------------------------------------------------------------------------

def run_cmd(args: argparse.Namespace) -> None:
    """spectra run <file>  — compile then execute."""
    suffix = ".exe" if sys.platform == "win32" else ""
    with tempfile.NamedTemporaryFile(suffix=suffix, delete=False) as f:
        binary = f.name

    try:
        if build(args.file, binary):
            if sys.platform != "win32":
                os.chmod(binary, 0o755)
            result = subprocess.run([binary])
            sys.exit(result.returncode)
    finally:
        if os.path.exists(binary):
            os.unlink(binary)


def build_cmd(args: argparse.Namespace) -> None:
    """spectra build <file> [-o output]  — compile to a binary."""
    src = Path(args.file)
    out = args.output or str(src.with_suffix(""))
    if build(args.file, out):
        print(f"[SPECTRA] Built: {out}")
    else:
        sys.exit(1)


def check_cmd(args: argparse.Namespace) -> None:
    """spectra check <file>  — run semantic analysis only."""
    try:
        with open(args.file, 'r', encoding='utf-8') as f:
            source = f.read()
    except OSError as e:
        print(f"[SPECTRA] Cannot read file '{args.file}': {e}", file=sys.stderr)
        sys.exit(1)

    lexer = Lexer(source)
    try:
        tokens = lexer.tokenize()
    except LexerError as e:
        print(f"[SPECTRA] Lex error: {e}", file=sys.stderr)
        sys.exit(1)

    parser = Parser(tokens)
    try:
        ast = parser.parse()
    except ParseError as e:
        print(f"[SPECTRA] Parse error: {e}", file=sys.stderr)
        sys.exit(1)

    sem = SemanticAnalyzer()
    ok = sem.analyze(ast)
    if sem.errors:
        for err in sem.errors:
            print(f"[SPECTRA] {err}", file=sys.stderr)
        sys.exit(1)
    print("[SPECTRA] OK — no errors.")


def tokens_cmd(args: argparse.Namespace) -> None:
    """spectra tokens <file>  — dump the token stream."""
    try:
        with open(args.file, 'r', encoding='utf-8') as f:
            source = f.read()
    except OSError as e:
        print(f"[SPECTRA] Cannot read file '{args.file}': {e}", file=sys.stderr)
        sys.exit(1)

    lexer = Lexer(source)
    try:
        tokens = lexer.tokenize()
    except LexerError as e:
        print(f"[SPECTRA] Lex error: {e}", file=sys.stderr)
        sys.exit(1)

    for tok in tokens:
        print(tok)


def ast_cmd(args: argparse.Namespace) -> None:
    """spectra ast <file>  — dump the AST."""
    import pprint

    try:
        with open(args.file, 'r', encoding='utf-8') as f:
            source = f.read()
    except OSError as e:
        print(f"[SPECTRA] Cannot read file '{args.file}': {e}", file=sys.stderr)
        sys.exit(1)

    lexer = Lexer(source)
    try:
        tokens = lexer.tokenize()
    except LexerError as e:
        print(f"[SPECTRA] Lex error: {e}", file=sys.stderr)
        sys.exit(1)

    parser = Parser(tokens)
    try:
        ast = parser.parse()
    except ParseError as e:
        print(f"[SPECTRA] Parse error: {e}", file=sys.stderr)
        sys.exit(1)

    pprint.pprint(ast)


def predict_cmd(args: argparse.Namespace) -> None:
    """spectra predict <file>  — run a QFV prediction script."""
    try:
        with open(args.file, 'r', encoding='utf-8') as f:
            source = f.read()
    except OSError as e:
        print(f"[SPECTRA] Cannot read file '{args.file}': {e}", file=sys.stderr)
        sys.exit(1)

    lexer = Lexer(source)
    try:
        tokens = lexer.tokenize()
    except LexerError as e:
        print(f"[SPECTRA] Lex error: {e}", file=sys.stderr)
        sys.exit(1)

    parser = Parser(tokens)
    try:
        ast = parser.parse()
    except ParseError as e:
        print(f"[SPECTRA] Parse error: {e}", file=sys.stderr)
        sys.exit(1)

    # Run through the prediction interpreter (not the C code generator)
    from compiler.predict_interp import PredictInterpreter
    output_dir = args.output_dir or os.path.dirname(os.path.abspath(args.file))
    n_particles = int(args.particles) if args.particles else 10_000

    interp = PredictInterpreter(n_particles=n_particles, output_dir=output_dir)
    interp.run(ast)


def emit_cmd(args: argparse.Namespace) -> None:
    """spectra emit <file>  — dump generated C source."""
    c_code = compile_file(args.file)
    print(c_code)


# ---------------------------------------------------------------------------
# Argument parser + dispatch
# ---------------------------------------------------------------------------

def main() -> None:
    parser = argparse.ArgumentParser(
        prog="spectra",
        description="SPECTRA language compiler",
    )
    sub = parser.add_subparsers(dest="command", metavar="<command>")

    # run
    p_run = sub.add_parser("run", help="Compile and execute a .sp file")
    p_run.add_argument("file", help="Source file (.sp)")

    # build
    p_build = sub.add_parser("build", help="Compile a .sp file to a native binary")
    p_build.add_argument("file", help="Source file (.sp)")
    p_build.add_argument(
        "-o", "--output", default=None,
        metavar="OUTPUT",
        help="Output binary path (default: source filename without extension)",
    )

    # check
    p_check = sub.add_parser("check", help="Run semantic analysis only (no output)")
    p_check.add_argument("file", help="Source file (.sp)")

    # tokens
    p_tokens = sub.add_parser("tokens", help="Dump the token stream (debug)")
    p_tokens.add_argument("file", help="Source file (.sp)")

    # ast
    p_ast = sub.add_parser("ast", help="Dump the AST (debug)")
    p_ast.add_argument("file", help="Source file (.sp)")

    # predict
    p_predict = sub.add_parser("predict", help="Run a QFV prediction script (.sp with super/predict/show)")
    p_predict.add_argument("file", help="Source file (.sp)")
    p_predict.add_argument("-o", "--output-dir", default=None,
                           metavar="DIR", help="Output directory for plots and JSON")
    p_predict.add_argument("-n", "--particles", default=None,
                           metavar="N", help="Number of particles (default: 10000)")

    # emit
    p_emit = sub.add_parser("emit", help="Dump generated C source")
    p_emit.add_argument("file", help="Source file (.sp)")

    args = parser.parse_args()

    if args.command is None:
        parser.print_help()
        sys.exit(0)

    dispatch = {
        "run":     run_cmd,
        "build":   build_cmd,
        "check":   check_cmd,
        "tokens":  tokens_cmd,
        "ast":     ast_cmd,
        "emit":    emit_cmd,
        "predict": predict_cmd,
    }
    dispatch[args.command](args)


if __name__ == "__main__":
    main()
