# stdlib/repl.sp -- Interactive REPL for SPECTRA
# Uses input() for keyboard reading and eval_expr for expression evaluation.
# Maintains a persistent variable scope across turns.
#
# Usage:  spectra repl.sp    (run directly)
# Or:     import relib/repl as repl; repl.run()
#
# Commands:
#   quit / exit   -- leave the REPL
#   clear         -- clear the variable scope
#   vars          -- show all defined variables
#   help          -- show help

import eval_expr as ev

func _repl_show_vars(scope, keys):
    if len(keys) == 0:
        print("(no variables defined)")
        return
    i = 0
    while i < len(keys):
        k = keys[i]
        v = scope[k]
        print(k + " = " + tostr(v))
        i = i + 1

func _repl_is_assignment(line):
    # Check if line looks like "name = expr"
    eq = line.find("=")
    if eq < 0:
        return false
    if eq == 0:
        return false
    # Check = is not ==
    if eq + 1 < len(line) and line.sub(eq+1, eq+2) == "=":
        return false
    # Check char before = is not !, <, >
    pre = line.sub(eq-1, eq)
    if pre == "!" or pre == "<" or pre == ">":
        return false
    return true

func _repl_split_assign(line):
    eq = line.find("=")
    name = line.sub(0, eq).strip()
    expr = line.sub(eq + 1).strip()
    return [name, expr]

func run():
    print("SPECTRA REPL  (type 'help' for commands, 'quit' to exit)")
    print("")
    scope = {}
    scope_keys = []
    running = true
    while running:
        line = input(">>> ")
        if line == null:
            running = false
        else:
            trimmed = line.strip()
            if trimmed == "quit" or trimmed == "exit":
                print("Bye.")
                running = false
            else:
                if trimmed == "help":
                    print("Commands: quit, exit, clear, vars")
                    print("Expressions: 2+3, x=5, x*2, \"hello\"+\" world\"")
                    print("Comparisons: x==5, x>3, x!=0")
                    print("Logic: true and false, not x, x or y")
                else:
                    if trimmed == "clear":
                        scope = {}
                        scope_keys = []
                        print("Variables cleared.")
                    else:
                        if trimmed == "vars":
                            _repl_show_vars(scope, scope_keys)
                        else:
                            if len(trimmed) > 0:
                                is_assign = _repl_is_assignment(trimmed)
                                if is_assign:
                                    parts = _repl_split_assign(trimmed)
                                    name = parts[0]
                                    expr = parts[1]
                                    val = ev.eval_expr(expr, scope)
                                    scope.set(name, val)
                                    if not scope_keys.find(name) >= 0:
                                        scope_keys.append(name)
                                    print(name + " = " + tostr(val))
                                if not is_assign:
                                    result = ev.eval_expr(trimmed, scope)
                                    print(tostr(result))
