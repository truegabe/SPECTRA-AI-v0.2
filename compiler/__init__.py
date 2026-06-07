"""SPECTRA compiler package."""

from .lexer import Lexer, LexerError, Token, TokenType
from .parser import Parser, ParseError
from .semantic import SemanticAnalyzer, SemanticError
from .codegen import CodeGen, CodeGenError

__version__ = "0.1.0"
__all__ = [
    "Lexer", "LexerError", "Token", "TokenType",
    "Parser", "ParseError",
    "SemanticAnalyzer", "SemanticError",
    "CodeGen", "CodeGenError",
]
