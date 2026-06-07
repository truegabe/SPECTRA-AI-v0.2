# test_parser.sp -- verify the parser produces correct trees

import mparse as mp

func check(s):
    e = mp.parse(s)
    print(s, "  ->  ", mp.node_to_str(e))

print("=== EXPRESSIONS ===")
check("2 + 3")
check("2 + 3 * 4")
check("(2 + 3) * 4")
check("x + 1")
check("x^2 + 3x + 2")
check("2x^2 - 5x + 7")
check("3(x + 1)")
check("x y")
check("-x^2")
check("(-x)^2")
check("2^-3")
check("x^2^3")
check("sin(x) + cos(x)")
check("sqrt(x + 1)")
check("a/b/c")
check("1 + 2 - 3 + 4")

print("")
print("=== EQUATIONS ===")
eq1 = mp.parse_equation("x^2 + 5x + 6 = 0")
print("x^2 + 5x + 6 = 0  ->  is_eq=", eq1["is_eq"], " expr=", mp.node_to_str(eq1["expr"]))
eq2 = mp.parse_equation("x^2 = 4")
print("x^2 = 4  ->  expr=", mp.node_to_str(eq2["expr"]))
eq3 = mp.parse_equation("2x + 6 = 0")
print("2x + 6 = 0  ->  expr=", mp.node_to_str(eq3["expr"]))

print("")
print("=== ERRORS ===")
check("x +")
check("(x + 1")
check("3 +* 4")

print("")
print("PARSER TEST DONE")
