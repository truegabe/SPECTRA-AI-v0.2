#!/usr/bin/env python3
"""
SPECTRA language — root launcher
Usage: python spectra.py <command> <file.sp> [options]
"""
import sys
import os

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from compiler.cli import main

if __name__ == "__main__":
    main()
