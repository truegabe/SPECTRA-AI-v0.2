# stdlib/math_extra.sp -- Math functions missing from SPECTRA's math module
import math

func factorial(n):
    if n <= 1:
        return 1
    result = 1
    i = 2
    while i <= n:
        result = result * i
        i = i + 1
    return result

func gcd(a, b):
    a2 = a
    b2 = b
    if a2 < 0:
        a2 = -a2
    if b2 < 0:
        b2 = -b2
    while b2 != 0:
        tmp = b2
        b2 = a2 % b2
        a2 = tmp
    return a2

func lcm(a, b):
    if a == 0 or b == 0:
        return 0
    return toint((a * b) / gcd(a, b))

func is_prime(n):
    if n < 2:
        return false
    if n == 2:
        return true
    if n % 2 == 0:
        return false
    i = 3
    while i * i <= n:
        if n % i == 0:
            return false
        i = i + 2
    return true

func primes_to(n):
    result = []
    i = 2
    while i <= n:
        if is_prime(i):
            result.append(i)
        i = i + 1
    return result

func combinations(n, k):
    if k > n:
        return 0
    if k == 0 or k == n:
        return 1
    # Use Pascal's triangle formula
    result = 1
    i = 0
    while i < k:
        result = result * (n - i)
        result = toint(result / (i + 1))
        i = i + 1
    return result

func permutations(n, k):
    if k > n:
        return 0
    return toint(factorial(n) / factorial(n - k))

func power_mod(base, exp, mod):
    result = 1
    base2 = base % mod
    e = exp
    while e > 0:
        if e % 2 == 1:
            result = (result * base2) % mod
        e = toint(e / 2)
        base2 = (base2 * base2) % mod
    return result

func clamp(x, lo, hi):
    if x < lo:
        return lo
    if x > hi:
        return hi
    return x

func lerp(a, b, t):
    return a * 1.0 + t * (b * 1.0 - a * 1.0)

func sign(x):
    if x > 0:
        return 1
    if x < 0:
        return -1
    return 0

func round_to(x, decimals):
    factor = math.pow(10, decimals)
    return math.round(x * factor) * 1.0 / factor

func digits_of(n):
    if n == 0:
        return [0]
    result = []
    v = n
    if v < 0:
        v = -v
    while v > 0:
        result.append(v % 10)
        v = toint(v / 10)
    # Reverse
    reversed_d = []
    i = len(result) - 1
    while i >= 0:
        reversed_d.append(result[i])
        i = i - 1
    return reversed_d

func digit_sum(n):
    ds = digits_of(n)
    total = 0
    for d in ds:
        total = total + d
    return total

func is_perfect(n):
    if n < 2:
        return false
    s = 1
    i = 2
    while i * i <= n:
        if n % i == 0:
            s = s + i
            if i != toint(n / i):
                s = s + toint(n / i)
        i = i + 1
    return s == n

func fibonacci(n):
    if n <= 0:
        return []
    if n == 1:
        return [0]
    result = [0, 1]
    i = 2
    while i < n:
        result.append(result[i-1] + result[i-2])
        i = i + 1
    return result
