# SPECTRA Language — Full Design Plan

---

## 0. Name & Philosophy

**Working name: SPECTRA**
*(Spectral Processing Engine for Cognitive Tensor Runtime Architecture)*

### Core Philosophy
Most languages model data as **values** (what something is).
SPECTRA models data as **states** (what something could be, with certainty or probability).

Every piece of data is a Specton — a unit that can be:
- Certain (fixed)
- Bounded (range)
- Uncertain (wave / probabilistic)

This is not quantum computing. It is a new **computational metaphor** closer to
how biological systems (brains) and physical systems (signals) actually work.

---

## 1. The Specton — Core Data Unit

### 1.1 What Is a Specton?

A Specton is the smallest unit of data in SPECTRA.
It is analogous to a bit in C, but instead of 2 states (0/1), it has **10 states (0–9)**.

It also has three **modes** that control how those states are held:

```
Mode 0 — FIXED:  one definite value         → value is exactly 7
Mode 1 — RANGE:  a span of active values    → value is somewhere in 2..8
Mode 2 — WAVE:   weighted superposition     → value is 3 at 20%, 7 at 80%
```

### 1.2 Internal Representation (how it maps to C)

```c
typedef enum { FIXED = 0, RANGE = 1, WAVE = 2 } SpectMode;

typedef struct {
    SpectMode mode;
    union {
        uint8_t  fixed_val;          // Mode 0: value 0–9
        struct {
            uint8_t lo;              // Mode 1: range low bound
            uint8_t hi;              // Mode 1: range high bound
        } range;
        float wave[10];              // Mode 2: weight[0..9], sums to 1.0
    } data;
} Specton;
```

Size: ~44 bytes per Specton (optimized with SIMD alignment).

### 1.3 Specton Operations

| Operation        | Description                                               | Modes       |
|-----------------|-----------------------------------------------------------|-------------|
| `collapse()`    | Returns the highest-weight value (or midpoint of range)   | All         |
| `observe()`     | Randomly samples weighted by wave amplitudes              | Wave        |
| `amplify(f)`    | Scales all weights by factor f                            | Wave        |
| `attenuate(f)`  | Reduces all weights by factor f                           | Wave        |
| `spread(s)`     | Constructive interference — combines two wave Spectons    | Wave        |
| `interfere(s)`  | Destructive interference — subtracts weights              | Wave        |
| `resonate(s)`   | Returns states where both Spectons have high weight       | Wave        |
| `normalize()`   | Rescales wave weights so they sum to 1.0                  | Wave        |
| `to_wave()`     | Converts Fixed or Range into Wave mode                    | Fixed/Range |
| `to_fixed()`    | Collapses to Fixed mode (uses highest weight)             | All         |
| `peak()`        | Returns the state index with the highest weight           | Wave        |
| `entropy()`     | Returns the Shannon entropy of the wave (uncertainty)     | Wave        |

### 1.4 Specton Arithmetic

Operations between two Spectons produce a new Specton.

```
FIXED  + FIXED  → FIXED  (standard decimal math, wraps at 10)
FIXED  + WAVE   → WAVE   (shifts the wave by the fixed value)
WAVE   + WAVE   → WAVE   (element-wise weight addition + normalize)
RANGE  + RANGE  → RANGE  (sum of ranges, clamped to 0..9)
WAVE   * WAVE   → WAVE   (element-wise weight multiplication + normalize)
```

Multiplication in Wave mode is equivalent to **pattern correlation** —
if both Spectons weight the same states highly, the result is a strong signal there.
This is the foundation of neural-like computation.

---

## 2. Type System

Everything in SPECTRA is built on top of Specton.

### 2.1 Primitive Types

| Type       | Description                          | Size       |
|-----------|--------------------------------------|------------|
| `spect`   | Single Specton                       | 44 bytes   |
| `decint`  | Array of N Spectons (integer-like)   | 44*N bytes |
| `wavfloat`| Wave Specton treated as real number  | 44 bytes   |
| `bool`    | Specton collapsed to 0 or 1          | 44 bytes   |

### 2.2 Composite Types

| Type              | Description                                     |
|------------------|-------------------------------------------------|
| `SpectArray[N]`  | 1D array of N Spectons                          |
| `SpectTensor[N,M,...]` | N-dimensional Specton array              |
| `SpectMatrix[R,C]` | 2D tensor with matrix operations             |
| `struct`         | User-defined composite type (like C struct)     |
| `func`           | First-class function type                       |

### 2.3 Type Inference

Types are inferred when possible:

```spectra
x = 7           # x: spect (fixed mode, value 7)
y = ~{3:0.2, 7:0.8}~    # y: spect (wave mode)
z = |[2..8]|    # z: spect (range mode)
mat = zeros[4,4]    # mat: SpectMatrix[4,4]
```

Explicit annotation:

```spectra
x: spect = 7
weights: SpectMatrix[256, 256] = zeros()
bias: SpectArray[256] = fill(~{5:0.5, 6:0.5}~)
```

---

## 3. Syntax Specification

### 3.1 Syntax Rules

- **Indentation-based blocks** (like Python — 4 spaces)
- **Optional semicolons** (newline is a statement end)
- **Type annotations with colon** (`x: spect = 7`)
- **Return type with arrow** (`func foo() -> spect:`)
- **Decorators with @** for special behaviors

### 3.2 Literals

```spectra
# Fixed Specton
s = 7

# Range Specton
s = |[2..8]|

# Wave Specton (state:weight pairs)
s = ~{0:0.1, 3:0.4, 7:0.8, 9:0.6}~

# Normalized wave (auto-normalizes weights to sum 1.0)
s = ~!{3:2, 7:5}~    # weights become 3/7 ≈ 0.43, 5/7 ≈ 0.71 → normalized

# SpectArray literal
arr = [1, 3, ~{2:0.5, 6:0.5}~, 9]

# SpectMatrix literal
mat = [
    [1, 2, 3],
    [4, 5, 6],
    [7, 8, 9]
]
```

### 3.3 Operators

| Operator  | Meaning                                    |
|----------|--------------------------------------------|
| `+`      | Specton addition                           |
| `-`      | Specton subtraction                        |
| `*`      | Specton multiplication (correlation)       |
| `/`      | Specton division                           |
| `**`     | Power                                      |
| `@`      | Matrix multiplication (SpectMatrix)        |
| `~>`     | Collapse operator (wave → fixed)           |
| `<~`     | Spread operator (fixed → wave)             |
| `><`     | Interference (destructive)                 |
| `<>`     | Resonance (find shared peaks)              |
| `?`      | Observe (probabilistic sample)             |
| `==`     | Equality (checks mode + value/weights)     |
| `~=`     | Fuzzy equality (within entropy tolerance)  |

### 3.4 Control Flow

```spectra
# Standard conditional
if x == 5:
    do_something()
elif x == 3:
    do_other()
else:
    fallback()

# Wave-conditional (branches on ALL active states simultaneously)
wave_if x:
    at 3: handle_low()
    at 7: handle_mid()
    at 9: handle_high()
    else: handle_unknown()

# Standard for loop
for i in range(100):
    process(i)

# Wave for loop (iterates over all active states of a Wave Specton)
for state, weight in x.states():
    apply(state, weight)

# While loop
while not converged:
    train_step()

# Pattern match on Specton mode
match x:
    Fixed(v):   print("certain: " + v)
    Range(lo, hi): print("between " + lo + " and " + hi)
    Wave(w):    print("uncertain, peak at " + w.peak())
```

### 3.5 Functions

```spectra
# Basic function
func add(a: spect, b: spect) -> spect:
    return a + b

# Function with wave output
func activate(signal: spect) -> spect:
    return signal.amplify(0.9).normalize()

# No return type (void)
func log(msg: str) -> void:
    print(msg)

# Generic function (works for any Specton-derived type)
func<T: SpectTensor> dot(a: T, b: T) -> T:
    return a @ b
```

### 3.6 Decorators

| Decorator     | Effect                                              |
|--------------|-----------------------------------------------------|
| `@parallel`  | Run function body in parallel threads (no GIL)      |
| `@unsafe`    | Allow raw pointers, manual memory, inline C         |
| `@inline`    | Force inline expansion at call site                 |
| `@memoize`   | Cache results for repeated inputs                   |
| `@gpu`       | Hint to compile loop body for GPU execution         |
| `@simd`      | Force SIMD vectorization for array loops            |

```spectra
@parallel
func train_batch(batch: SpectTensor[32, 256]) -> void:
    for i in range(32):
        forward_pass(batch[i])

@unsafe
func raw_buffer(size: int) -> *byte:
    ptr: *byte = alloc(size)
    return ptr

@gpu
func convolve(kernel: SpectMatrix[3,3], input: SpectMatrix[256,256]) -> SpectMatrix[256,256]:
    ...
```

### 3.7 Raw C Escape Hatch

```spectra
@c_inline:
    int result = custom_simd_op(a_ptr, b_ptr, 256);
    memcpy(dst, src, n * sizeof(Specton));
```

### 3.8 Memory Management

```spectra
# Safe mode (default) — reference counted
x = alloc SpectTensor[256, 256]   # auto-freed when out of scope

# Unsafe mode — manual
@unsafe:
    ptr: *Specton = raw_alloc(256 * sizeof(Specton))
    ptr[0] = 7
    raw_free(ptr)
```

### 3.9 Structs

```spectra
struct Neuron:
    weights: SpectArray[256]
    bias: spect
    activation: func(spect) -> spect

    func fire(input: SpectArray[256]) -> spect:
        signal = dot(self.weights, input) + self.bias
        return self.activation(signal)
```

### 3.10 Modules & Imports

```spectra
import spectra.neural as nn
import spectra.tensor as T
import spectra.memory as mem
from spectra.math import collapse_all, entropy_sum
```

---

## 4. Compiler Architecture

The compiler is a **source-to-source transpiler**: SPECTRA → C.
The generated C is then compiled by GCC or Clang to native machine code.

### 4.1 Pipeline

```
Source (.sp file)
       │
       ▼
  ┌─────────┐
  │  LEXER  │   Converts raw text → stream of tokens
  └────┬────┘
       │
       ▼
  ┌─────────┐
  │ PARSER  │   Converts token stream → Abstract Syntax Tree (AST)
  └────┬────┘
       │
       ▼
  ┌───────────────┐
  │ SEMANTIC      │   Type checking, scope resolution, mode inference
  │ ANALYZER      │
  └───────┬───────┘
          │
          ▼
  ┌───────────────┐
  │ OPTIMIZER     │   Constant folding, dead code, wave simplification
  └───────┬───────┘
          │
          ▼
  ┌───────────────┐
  │ C CODE GEN    │   Emits valid, optimized C code
  └───────┬───────┘
          │
          ▼
  Generated .c file
       │
       ▼
  GCC / Clang
       │
       ▼
  Native binary
```

### 4.2 Lexer

Handles:
- Keywords: `func`, `struct`, `if`, `elif`, `else`, `for`, `while`, `return`,
  `import`, `from`, `match`, `wave_if`, `at`, `in`, `and`, `or`, `not`,
  `true`, `false`, `alloc`, `free`, `null`
- Types: `spect`, `decint`, `wavfloat`, `bool`, `str`, `void`, `int`, `float`
- Operators: `+`, `-`, `*`, `/`, `**`, `@`, `~>`, `<~`, `><`, `<>`, `?`,
  `==`, `!=`, `~=`, `<`, `>`, `<=`, `>=`, `=`, `->`, `:`
- Literals: integer, float, string, Specton Fixed, Specton Range, Specton Wave
- Delimiters: `(`, `)`, `[`, `]`, `{`, `}`, `,`, `.`
- Special: `~{...}~` for Wave literal, `|[...]|` for Range literal
- Comments: `#` to end of line
- Decorators: `@identifier`
- Indentation: tracks indent/dedent as virtual tokens (INDENT, DEDENT)

### 4.3 Parser

Recursive-descent parser. Produces an AST.

**AST Node Types:**
```
Program
├── Import
├── FuncDef
│   ├── Decorator[]
│   ├── Param[]
│   ├── ReturnType
│   └── Body (Block)
├── StructDef
│   ├── Field[]
│   └── Method[]
├── Assignment
├── BinaryOp
├── UnaryOp
├── Call
├── Index
├── Attribute
├── If / WaveIf
├── For / WaveFor
├── While
├── Match
├── Return
├── SpectLiteral (Fixed / Range / Wave)
├── ArrayLiteral
├── TensorLiteral
└── CInline
```

### 4.4 Semantic Analyzer

Responsibilities:
- **Symbol table**: tracks variables, their types, and scope
- **Type checking**: ensures operations are valid for the given Specton modes
- **Mode inference**: determines if a Specton will be Fixed/Range/Wave at compile time
- **Decorator validation**: checks @unsafe is only used in allowed contexts
- **Generic resolution**: resolves `T` in generic functions to concrete types

### 4.5 Optimizer

- **Constant folding**: `3 + 4` → `7` at compile time
- **Wave simplification**: if all weights in a Wave collapse to same value, reduce to Fixed
- **Dead code elimination**: remove unreachable branches
- **Loop unrolling**: for small fixed-bound loops
- **Inline expansion**: @inline functions replaced at call site

### 4.6 C Code Generator

Maps SPECTRA constructs to C:

| SPECTRA                  | Generated C                                       |
|--------------------------|---------------------------------------------------|
| `x: spect = 7`           | `Specton x = spect_fixed(7);`                    |
| `x = ~{3:0.4, 7:0.6}~`  | `Specton x = spect_wave((float[]){...});`        |
| `x.collapse()`           | `spect_collapse(x)`                              |
| `x + y`                  | `spect_add(x, y)`                                |
| `x * y`                  | `spect_mul(x, y)`                                |
| `x ~> val`               | `spect_collapse_into(&x, &val)`                  |
| `@parallel func`         | `pthread_create(...)` + thread wrapper           |
| `@gpu loop`              | OpenCL kernel or CUDA kernel                     |
| `SpectTensor[N,M]`       | `Specton tensor[N][M]`                           |
| `alloc SpectTensor[N]`   | `spect_tensor_alloc(N)` (ref-counted)            |
| `@c_inline:`             | Direct C code insertion                          |

---

## 5. Standard Library

### 5.1 `spectra.core`
- All Specton operations (`collapse`, `observe`, `spread`, `resonate`, etc.)
- Basic I/O (`print`, `input`, `read_file`, `write_file`)
- String operations
- Math functions (`sin`, `cos`, `sqrt`, `log`, etc. — all Specton-aware)

### 5.2 `spectra.tensor`
- `zeros(shape)` — all-zero SpectTensor
- `ones(shape)` — all-one SpectTensor
- `fill(val, shape)` — fill with a Specton value
- `random_wave(shape)` — random wave-mode SpectTensor
- `dot(a, b)` — dot product
- `matmul(a, b)` — matrix multiplication
- `transpose(a)` — matrix transpose
- `reshape(a, shape)` — reshape tensor
- `slice(a, start, end)` — tensor slicing
- `entropy_map(a)` — returns tensor of per-Specton entropy values
- `collapse_all(a)` — collapses every Specton in tensor to Fixed mode

### 5.3 `spectra.neural`
- `Layer` — base struct for neural layers
- `DenseLayer(in, out)` — fully connected layer using SpectMatrix weights
- `WaveLayer(in, out)` — layer where weights stay in Wave mode during forward pass
- `SpectActivation` — activation functions (relu_spect, sigmoid_spect, wave_softmax)
- `Network` — chainable layer container
- `forward(net, input)` — run a forward pass
- `backward(net, loss)` — backpropagation
- `sgd(net, lr)` — SGD optimizer
- `wave_loss(predicted, actual)` — loss using Wave interference (not just MSE)

### 5.4 `spectra.memory`
- `alloc(n)` — reference-counted allocation
- `raw_alloc(n)` / `raw_free(ptr)` — unsafe manual allocation
- `arena(size)` — arena allocator for bulk operations
- `pool(type, n)` — object pool allocator
- `gc_collect()` — force garbage collection pass

### 5.5 `spectra.thread`
- `spawn(func, args)` — launch a true OS thread
- `join(thread)` — wait for thread to finish
- `mutex()` / `lock(m)` / `unlock(m)` — mutual exclusion
- `channel(T)` — typed message-passing channel between threads
- `barrier(n)` — synchronize N threads at a point
- `wave_pool(n, func)` — thread pool that distributes wave states across workers

### 5.6 `spectra.gpu` *(Phase 3)*
- `gpu_alloc(shape)` — allocate tensor on GPU
- `gpu_send(tensor)` — copy host tensor to GPU
- `gpu_recv(gpu_tensor)` — copy GPU tensor to host
- `gpu_kernel(func)` — compile a function as a GPU kernel
- `gpu_exec(kernel, args)` — launch a GPU kernel

### 5.7 `spectra.simd`
- `simd_add(a, b)` — vectorized addition on SpectArray
- `simd_mul(a, b)` — vectorized multiplication
- `simd_collapse(arr)` — vectorized collapse of SpectArray
- Auto-applied when `@simd` decorator is used on loops

---

## 6. Implementation Roadmap

### Phase 1 — MVP (Weeks 1–4)
**Goal: a working language that can run basic programs**

- [ ] Define all token types and write the Lexer
- [ ] Write the recursive-descent Parser for core constructs
  - Functions, variables, if/else, for, while, return
  - Fixed and Wave Specton literals
- [ ] Build AST node classes
- [ ] Write basic C code generator (no optimizer yet)
- [ ] Implement `spectra.core` in C (Specton struct + core ops)
- [ ] Build CLI: `spectra run file.sp` and `spectra build file.sp`
- [ ] Hello World works:
  ```spectra
  func main() -> void:
      x: spect = 7
      print(x)
  ```

### Phase 2 — Core Language (Weeks 5–10)
**Goal: full syntax + type system**

- [ ] Add Range and Wave Specton literals + operations
- [ ] Add `wave_if` and `wave_for` constructs
- [ ] Add `match` pattern matching
- [ ] Add `struct` with methods
- [ ] Add `SpectArray` and `SpectMatrix` types
- [ ] Implement Semantic Analyzer (type checking + scope)
- [ ] Add `@parallel` decorator (pthreads in generated C)
- [ ] Implement `spectra.tensor` library
- [ ] Add module/import system
- [ ] Error messages with file + line number

### Phase 3 — Power Features (Weeks 11–18)
**Goal: neural network capability**

- [ ] Implement `spectra.neural` (layers, forward/backward pass)
- [ ] Add `@unsafe` + raw memory + pointers
- [ ] Add `@c_inline` escape hatch
- [ ] Add `@simd` decorator (auto-vectorization hints to GCC)
- [ ] Implement `spectra.thread` (full threading library)
- [ ] Add generic functions (`func<T>`)
- [ ] Add `@memoize` decorator
- [ ] Optimizer: constant folding + dead code elimination
- [ ] `spectra.gpu` stub (OpenCL backend)

### Phase 4 — Tooling (Weeks 19–24)
**Goal: usable developer experience**

- [ ] `spectra fmt` — auto-formatter
- [ ] `spectra check` — type-check without compiling
- [ ] `spectra repl` — interactive REPL
- [ ] VS Code syntax highlighting extension
- [ ] Standard error codes + helpful messages
- [ ] Debugger integration (map back to .sp lines from C)
- [ ] Package manager (`spectra add package_name`)
- [ ] Docs generator from struct/func annotations

---

## 7. File & Directory Structure

```
spectra/
├── compiler/
│   ├── lexer.py          # Tokenizer
│   ├── parser.py         # AST builder
│   ├── ast_nodes.py      # AST node class definitions
│   ├── semantic.py       # Type checker + scope analyzer
│   ├── optimizer.py      # AST-level optimizations
│   ├── codegen.py        # C code generator
│   └── cli.py            # Command-line interface
│
├── runtime/              # The C runtime (compiled into every program)
│   ├── specton.h         # Specton struct + all core operations
│   ├── specton.c
│   ├── tensor.h          # SpectArray / SpectMatrix / SpectTensor
│   ├── tensor.c
│   ├── memory.h          # Allocators
│   ├── memory.c
│   ├── thread.h          # Threading primitives
│   ├── thread.c
│   └── simd.h            # SIMD intrinsic wrappers
│
├── stdlib/               # Standard library written in SPECTRA
│   ├── neural.sp
│   ├── math.sp
│   ├── io.sp
│   └── gpu.sp
│
├── examples/
│   ├── hello.sp
│   ├── neural_net.sp
│   ├── wave_demo.sp
│   └── parallel_train.sp
│
├── tests/
│   ├── test_lexer.py
│   ├── test_parser.py
│   ├── test_codegen.py
│   └── test_runtime.c
│
└── docs/
    ├── specton.md
    ├── syntax.md
    └── stdlib.md
```

---

## 8. Example Programs

### 8.1 Hello World

```spectra
func main() -> void:
    print("Hello from SPECTRA")
```

### 8.2 Wave Arithmetic

```spectra
func main() -> void:
    a = ~{3:0.3, 7:0.9}~
    b = ~{2:0.5, 7:0.7}~

    c = a * b             # resonance multiplication
    print(c.peak())       # → 7 (shared high state)
    print(c.entropy())    # how uncertain is c?

    val = c ~> v          # collapse to fixed
    print(val)            # → 7
```

### 8.3 Simple Neural Layer

```spectra
import spectra.neural as nn
import spectra.tensor as T

func main() -> void:
    layer = nn.DenseLayer(256, 128)
    input = T.random_wave([256])

    output = nn.forward(layer, input)
    print(output.shape())
    print(T.entropy_map(output).mean())
```

### 8.4 Parallel Training

```spectra
import spectra.neural as nn
import spectra.tensor as T

struct Brain:
    layers: [nn.DenseLayer]
    lr: spect

    @parallel
    func train(data: SpectTensor[1000, 256]) -> void:
        for batch in data.batches(32):
            loss = nn.forward(self.layers, batch)
            nn.backward(self.layers, loss)
            nn.sgd(self.layers, self.lr)

func main() -> void:
    brain = Brain(
        layers = [nn.DenseLayer(256, 128), nn.DenseLayer(128, 10)],
        lr = 0.01
    )
    data = T.random_wave([1000, 256])
    brain.train(data)
```

### 8.5 Raw Memory (unsafe)

```spectra
@unsafe
func manual_buffer() -> void:
    size = 1024
    buf: *Specton = raw_alloc(size * sizeof(Specton))

    for i in range(size):
        buf[i] = i % 10

    print(buf[42])
    raw_free(buf)
```

---

## 9. What Makes SPECTRA New

| Feature               | Python | C    | Rust | SPECTRA |
|-----------------------|--------|------|------|---------|
| GIL-free threads      | No     | Yes  | Yes  | Yes     |
| Manual memory         | No     | Yes  | Yes  | Yes (@unsafe) |
| High-level syntax     | Yes    | No   | Partial | Yes  |
| Wave/probabilistic data | No   | No   | No   | **Yes** |
| Base-10 native unit   | No     | No   | No   | **Yes** |
| Neural-native types   | No     | No   | No   | **Yes** |
| 3-mode data (Fixed/Range/Wave) | No | No | No | **Yes** |
| Entropy as a first-class op | No | No | No | **Yes** |

---

## 10. First Build Target

Start here: get a program that can run this:

```spectra
func main() -> void:
    x: spect = ~{3:0.4, 7:0.8}~
    y = x.collapse()
    print(y)
```

That requires:
1. Lexer (tokenize the above)
2. Parser (build AST)
3. C codegen (emit valid C using `specton.h`)
4. Runtime (`specton.h` with `spect_wave`, `spect_collapse`, `spect_print`)
5. CLI (`spectra run hello.sp`)

Once that works, everything else builds on top.
