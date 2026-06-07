# stdlib/error.sp -- Structured error handling for SPECTRA
#
# SPECTRA's try/except catches errors as plain strings.
# This module provides a convention for structured errors as dicts,
# making error types distinguishable and stackable.
#
# Usage:
#   import error as err
#
#   # Create and raise
#   e = err.make("ValueError", "x must be positive")
#   # In try/except, check if caught value is a structured error:
#   try:
#       ...
#   except e:
#       if err.is_error(e):
#           print(err.type_of(e), err.msg_of(e))
#
# Functions:
#   make(type, message)    -> error dict
#   is_error(e)            -> true if e is a structured error dict
#   type_of(e)             -> error type string
#   msg_of(e)              -> error message string
#   raise_error(type, msg) -> raises a structured error string (SPECTRA raise)
#   wrap(e, context)       -> wrap an existing error with more context
#   assert_true(cond, msg) -> raise ValueError if cond is false
#   assert_not_null(v,msg) -> raise ValueError if v is null

func make(err_type, message):
    e = {}
    e.set("__error__", true)
    e.set("type", err_type)
    e.set("message", message)
    return e

func is_error(e):
    if e == null:
        return false
    if type(e) != "map":
        return false
    return e.has("__error__") and e["__error__"] == true

func type_of(e):
    if not is_error(e):
        return "UnknownError"
    return e["type"]

func msg_of(e):
    if not is_error(e):
        return tostr(e)
    return e["message"]

func to_string(e):
    if not is_error(e):
        return tostr(e)
    return e["type"] + ": " + e["message"]

func wrap(e, context):
    if is_error(e):
        return make(e["type"], context + " -> " + e["message"])
    return make("WrappedError", context + " -> " + tostr(e))

func is_type(e, err_type):
    if not is_error(e):
        return false
    return e["type"] == err_type

# Standard error type constructors
func value_error(msg):
    return make("ValueError", msg)

func type_error(msg):
    return make("TypeError", msg)

func runtime_error(msg):
    return make("RuntimeError", msg)

func not_found_error(name):
    return make("NotFoundError", "not found: " + name)

func io_error(msg):
    return make("IOError", msg)

func parse_error(msg):
    return make("ParseError", msg)

# Assertion helpers — return error or null (caller decides whether to raise)
func assert_true(cond, msg):
    if not cond:
        return value_error(msg)
    return null

func assert_not_null(v, msg):
    if v == null:
        return value_error(msg)
    return null

func assert_type(v, expected_type, msg):
    if type(v) != expected_type:
        return type_error(msg + " (got " + type(v) + ", expected " + expected_type + ")")
    return null

# Format error for display
func format_error(e):
    if e == null:
        return "(no error)"
    if is_error(e):
        return "[" + e["type"] + "] " + e["message"]
    return tostr(e)
