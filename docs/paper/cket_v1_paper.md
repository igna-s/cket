# `|c>` (CKet): Compiling High-Level Hybrid Quantum-Classical C11 via GCC 11 Plugin Synthesis and Ownership Typing

**Author:** Ignacio Schwindt (`igna-s`)  
**Version:** `1.0.0-rc.3` Evaluation Manuscript (`v1.0` Release Candidate)  
**Companion Artifacts:** [Formal Core (`docs/formal-core.md`)](../formal-core.md) · [PDF (`output/pdf/cket_v1_paper.pdf`)](../../output/pdf/cket_v1_paper.pdf) · [LaTeX Source (`cket_v1_paper.tex`)](cket_v1_paper.tex) · [Benchmark Runner (`benchmarks/run_benchmarks.py`)](benchmarks/run_benchmarks.py) · [Evidence Bundle (`evidence/v1_benchmarks.json`)](evidence/v1_benchmarks.json)

---

## Abstract

Contemporary high-level quantum software stacks predominantly embed circuit builders inside Python (`Qiskit`, `Qrisp`, `ProjectQ`) or introduce standalone functional or domain-specific languages (`Silq`, `Quipper`, `Q#`). As a result, systems programmers lack a native compiler toolchain where standard ISO C11 semantics—integer promotion rules, `struct`/`union` bitfields, pointer borrows, dynamic heaps, IEEE-754 floating-point arithmetic, and C standard library utilities—apply cleanly to superposed registers with compile-time ownership checks and automatic ancilla uncomputation. We present **`|c>` (`CKet`)**, an experimental GCC 11 compiler plugin, typed quantum IR (`cket.qir`), reversible synthesis engine, and hybrid native C runtime built directly atop genuine GCC post-frontend GIMPLE lowering. CKet v1.0 pairs the **`Core-CKet`** linear ownership and Bennett uncomputation calculus with exact decomposed Clifford+T/CNOT resource reporting (`cket_backend --metrics`), IEEE-754 `float`/`double` and `<math.h>` synthesis, a 1024-wire sparse statevector simulator, and hardened Wave 2 C library adapters (`qsort`, `bsearch`, `strtok`, `snprintf`, `sscanf`). Across 117 reproducible benchmarks comparing CKet against Qiskit `2.6.2` and Qrisp `0.7.17` on a common primitive basis (`{cx, h, x, s, sdg, t, tdg, rz}`), CKet synthesizes arithmetic and oracle kernels in `21.9–52.1 ms` (up to `26.7x` faster than Qrisp and `15.0x` faster than Qiskit), emits `3.2x` fewer CNOTs than Qiskit on 8-bit QPE (`184` vs `590`), scales table-free to 64-bit integer division (`450` qubits, `4336.6 ms`) and `968`-qubit sparse execution (`23.15 ms`), and passes `415` native unit tests, `320` everyday-profile runtime checks, `40` compile-time rejections, `68,469` IEEE-754 checks, ASan/UBSan builds, and independent QuEST `3.7.0` OpenQASM 3 cross-checks with zero failures.

---

## 1. Introduction

Mainstream quantum programming relies heavily on Python host metaprogramming or specialized standalone languages. While Python frameworks excel at variational circuit exploration and device routing, they detach quantum programs from static C systems semantics: every arithmetic operation, bit-width rule, struct layout, and lifetime constraint is rebuilt inside library objects at Python runtime. On the opposite side, standalone languages like `Silq` contribute deep theoretical uncomputation safety but require learning a separate ecosystem rather than compiling standard ISO/IEC 9899:2011 (`C11`) programs with native compilers.

**CKet (`|c>`)** bridges this gap by introducing a `quant` type qualifier directly inside **GCC 11** via an out-of-tree plugin ([`src/cket_plugin.cpp`](../../src/cket_plugin.cpp)). Instead of implementing an approximate toy C parser, CKet lets GCC parse C11 headers, apply C11 arithmetic promotions (`uint8_t * uint8_t -> int`), resolve struct member offsets and bitfields, and optimize host control flow before extracting quantum IR (`cket.qir`). The native engine validates ownership and interval/branch contracts ([`src/engine/verify.c`](../../src/engine/verify.c)), synthesizes reversible circuits without hidden measurements, uncomputes intermediate ancillas automatically, and links a standalone ELF binary or exports static OpenQASM 3 and primitive resource metrics.

Earlier CKet documentation covered `v0.4.0` semantics (37 examples, 128-qubit ceiling, unexpanded `MCX` gate tallies). This manuscript documents the **`v1.0.0-rc.3`** architecture and makes four concrete contributions:

1. **`Core-CKet` Ownership & Uncomputation Calculus (`docs/formal-core.md`):** Formalized abstract syntax, ownership capability lattice (`Owned`, `BorrowedConst`, `BorrowedMut`, `Moved`, `Observed`), alias-free coherent branching rules, proofs of no-cloning and clean ancilla exit, and an explicit formal boundary separating `Core-CKet` from empirical GCC pass validation.
2. **Hardened Call Sequencing & Wave 2 C Library Adapters (`src/quantum_*.inc`):** Left-to-right call-argument hoisting (`__cket_carg_*`) preventing unsequenced inline `measure()` crashes; strict direct comparator checking in `qsort`; static multiset hit/miss and superposed presence tracking in `bsearch`; delimited scan safety in `strtok`; and step-adaptive `8 -> 16 -> 32`-bit table-free accumulators in `snprintf`/`sscanf`.
3. **Decomposed Clifford+T / V-Chain Accounting (`cket_backend --metrics`):** Hardware-faithful gate decomposition replacing opaque high-level `MCX` counts with primitive `{cx, h, x, s, t, rz}` tallies, V-chain clean-ancilla demand, and monotonic wall-clock synthesis timing (`qc_metrics_json`).
4. **Empirical Cross-Framework, 64-Bit, IEEE-754, and 1024-Wire Evaluation (`docs/paper/evidence/v1_benchmarks.json`):** Reproducible 117-row benchmark suite comparing CKet directly against `Qiskit 2.6.2` and `Qrisp 0.7.17`, characterizing exact speed advantages and gate-count tradeoffs.

---

## 2. Architecture & Compilation Pipeline

![CKet v1.0 Architecture Pipeline](figures/v1/fig1_architecture.png)

*Figure 1: Compilation, ownership verification, reversible synthesis, Clifford+T decomposition, and dual dense/sparse runtime pipeline.*

Every `.c` (or multi-translation-unit `.o` with `.cket_tu` sidecar) passed to `build/cket` compiles through five stages:

1. **GCC 11 Parsing & GIMPLE Hook:** `src/cket.c` invokes `gcc-11 -std=c11 -D__CKET__=1` loading `build/cket_plugin.so`. Standard `<math.h>`, `<stdint.h>`, `<stdlib.h>`, and `<string.h>` headers remain unmodified; `<quantum.h>` exposes `quant`, `superposition(lo, hi)`, `fourier`, `inverse_fourier`, `phase`, `find`, `find_known`, `search`, `measure`, and `reset` via C11 `_Generic` dispatch.
2. **Ownership, Borrows & Stdlib Lowering:** Before leaving the GCC plugin, `quantum_frontend.inc`, `quantum_semantics.inc`, and `quantum_memory.inc` construct static lifetimes, check single-ownership and alias-free borrows, lower bounded loops and `switch`/`if` control scopes, unwrap Wave 2 C library calls, and sequence inline `measure()` expressions across multi-argument classical calls (`__cket_carg_*`) so mid-circuit histories never race out of order under System V ABI argument evaluation.
3. **Typed IR Validation (`cket.qir` v1):** `src/engine/verify.c` and `arithmetic.inc` re-verify every register ID, dependency edge, division non-zero proof (`128`-bit divider scratch ceiling), shift bound ($0 \le s < w$), and branch interval proof (`ar_bound`, capped at a strict 16 MiB arm memory bound) before synthesis runs.
4. **Reversible Synthesis & `--metrics`:** Arithmetic (`+`, `-`, `*`, `/`, `%`, `<<`, comparisons), IEEE-754 `binary32`/`binary64` unpack/align/round/pack (`float_arithmetic.inc`), QFT, and Grover iterations (`find` / `find_known`) compile into gate lists (`qc_gate`). Users can emit OpenQASM 3 (`--emit-qasm`), legacy gate summaries (`--resources`), or JSON primitive metrics (`--metrics`).
5. **Hybrid Runtime & Statevector Simulation:** Native host ELF objects link `src/cket_runtime.c` + `libcket_quantum.a`. Dense simulation (`simulator.c`, default up to 24 physical qubits) or opt-in sparse simulation (`CKET_SIMULATOR=sparse`, `sparse_simulator.inc`, up to `QC_MAX_PHYSICAL = 1024` wires) executes dynamic runtime controls, measurements, and classical CPU branches with zero runtime Python or GCC dependency.

---

## 3. `Core-CKet` Formalization and Compiler Boundary

To state exact guarantees without overclaiming machine-checked proofs of every GCC pass, [`docs/formal-core.md`](../formal-core.md) isolates **`Core-CKet`**, the typed core IR emitted by the frontend:

- **No-Cloning & Disjoint Control (Theorem 1):** Each quantum owner holds a linear capability state (`Owned`, `BorrowedConst`, `BorrowedMut`, `Moved`, or `Observed`). Assigning `quant T y = x` transfers physical wire ownership linearly without allocation or cloning (`x -> Moved`). Coherent branches `if (e_q) { s1 } else { s2 }` require `measure`-free conditions, ban CPU side effects (`printf`, `i++`, inline assembly, backward `goto`), and enforce control-target wire disjointness ($W_c \cap W_t = \emptyset$), verified at gate emission (`!qc_mask_test(mask, target)`).
- **Clean Ancilla Uncomputation (Theorem 2):** Derived intermediates (`auto_clean_zeros`) register dependency edges (`deps`) blocking destructive overwrites or releases of input sources until all dependent inverses ($U_t^\dagger$) execute, guaranteeing scratch restoration to $|0\rangle$ with zero mid-circuit measurement.
- **GCC Integration Boundary:** While `Core-CKet` and `verify.c` prove ownership and uncomputation for emitted IR, optimization invariance across GCC `-O0`..`-Os` relies on a provisional internal `volatile` qualification marker backed by differential validation across 5 optimization levels, 415 unit tests, ASan/UBSan sanitization, and QuEST `3.7.0` QASM equivalence checks.

---

## 4. Hardened Call Sequencing & Wave 2 Standard Library Support

Everyday C code combines quantum computations with libc algorithms and inline diagnostic reads. Early Wave 2 integration revealed five edge failures that we diagnosed and resolved in `v1.0.0-rc.3`:

1. **Multi-Argument Measurement Sequencing:** GCC/x86_64 often evaluates arguments right-to-left (`printf(..., measure(a[0]), ..., measure(a[3]))`). Previously, evaluating `measure(a[3])` before earlier registers triggered premature `qhistory_end` unwinding. Hoisting `__cket_*` sub-expressions into left-to-right `__cket_carg_*` temporaries ensures deterministic source-order execution across `-O0` and `-O2`.
2. **`qsort` Comparator Classification:** Non-monotonic comparators such as modulo sorting (`cmp_mod3`) previously bypassed validation. Strict AST comparator analysis now permits only direct ascending or descending ordering matching the element type and signedness (`(a > b) - (a < b)` / `(a < b) - (a > b)`), explicitly rejecting custom orderings at compile time.
3. **`bsearch` Miss & Superposed Presence Tracking:** `expand_pointer_relation` previously treated all resolved quantum pointer bases as non-null (`ptr != NULL -> 1`). Hardening tracks static element multisets (rewriting definite misses to genuine `NULL`) and tracks superposed key matches via clean boolean registers (`quantum_bsearch_found`).
4. **`strtok` Delimiter & Exhaustion Semantics:** Leading consecutive delimiters (`",,a,b"`) are now cleanly skipped across bounded buffer indices, exhaustion returns genuine `NULL`, and buffers whose byte delimiter/NUL membership is itself superposed trigger explicit compile-time diagnostics.
5. **Bounded Multi-Digit & Signed `snprintf` / `sscanf`:** Format adapters now handle multi-digit `%u` and signed `%d` up to 16-bit bounded inputs (`<= 65535`). To eliminate exponential AST replication and 16 MiB `ar_branch` proof blowups when accumulating up to 6 characters, `sscanf` materializes step-adaptive SSA quantum accumulators (`8 -> 16 -> 32` bits) multiplied by constant `10` under single `COND_EXPR` selects plus unsigned modular negation, keeping `T3` signed round-trips `--no-tables`-clean (`0` table fallbacks) and trimming `%u` synthesis depth from `32,066` down to `4,259` (`88.9%` `MCX` reduction).

---

## 5. Decomposed Gate Metrics & Cross-Framework Benchmarks

### 5.1 Experimental Setup

All benchmarks ran inside Ubuntu `22.04` (WSL2 on an `Intel(R) Core(TM) i7-8750H CPU @ 2.20GHz`) using `gcc-11 (11.4.0)`, Python `3.10.12`, **Qiskit `2.6.2`**, and **Qrisp `0.7.17`**. Both Qiskit circuits (`CDKMRippleCarryAdder`, `RGQFTMultiplier`, `PhaseEstimation`, `GroverOperator`) and Qrisp kernels (`QuantumFloat`, `QuantumBool`, `@auto_uncompute`, `grovers_alg`, `QPE`) were compiled via `qiskit.transpile(..., basis_gates=['cx', 'h', 'x', 's', 'sdg', 't', 'tdg', 'rz'], optimization_level=0)` (with `optimization_level=1` recorded additionally). CKet circuits were measured with `build/cket_backend --metrics --no-tables`, which applies Barenco clean-ancilla V-chain decomposition (`Toffoli -> 6 CNOT + 7 T + 2 H + 1 S`; `C^n X -> 2n - 3` Toffolis; `C P(theta) -> 2 CNOT + 3 Rz`) onto exact `ckpt` gates. Timings report median milliseconds over 3 runs after 1 warmup run (`117/117` rows `status=ok`, stored in [`evidence/v1_benchmarks.json`](evidence/v1_benchmarks.json) and [`v1_benchmarks.csv`](evidence/v1_benchmarks.csv)).

### 5.2 Integer Scaling (`w = 4..64`, `--no-tables`)

![CKet Integer Scaling](figures/v1/fig2_integer_scaling.png)

*Figure 2: Table-free decomposed CNOT scaling (log scale) and peak physical qubits across `w = 4..64` for `add`, `sub`, `mul`, `div`, `mod`, `lt`, and `shl`.*

CKet synthesizes all seven integer operators **100% table-free (`--no-tables`)** from `4` to `64` bits within the `1024`-qubit physical ceiling:

- **Comparisons (`lt`, `64`-bit):** `194` physical qubits (`128` logical + `66` ancillas), `49,667` CNOTs, `57,344` T gates, `29.0 ms` total compilation + synthesis.
- **Modular Addition/Subtraction (`add`/`sub`, `64`-bit):** `256` qubits, `1,024,448` CNOTs, `1,194,816` T gates, `62.3 ms` (`18.2 ms` backend).
- **Shifts (`shl`, `64`-bit):** `256` qubits, `274,624` CNOTs, `320,320` T gates, `53.4 ms`.
- **Multiplication (`mul`, `64`-bit):** `256` qubits, `17,846,464` CNOTs, `20,820,800` T gates, `665.9 ms`. Note also CKet's explicit arithmetic contract caught uncast `uint16_t * uint16_t` narrowing UB in an initial `w=16` draft; writing an explicit `uint32_t` product prior to narrowing synthesized cleanly (`96` qubits, `1,018,416` CNOTs, `57.5 ms`).
- **Division & Modulo (`div`/`mod`, `64`-bit):** `450` / `513` physical qubits (`128`-bit divider scratch), `75.40M` CNOTs, `87.93M` T gates, `4.34 s` / `3.80 s` synthesis (`1.97 s` backend).

### 5.3 Cross-Framework Comparison (`CKet` vs `Qiskit 2.6.2` vs `Qrisp 0.7.17`)

| Benchmark | CKet Q / CNOT / T | CKet Time (ms) | Qiskit Q / CNOT / Param | Qiskit Time (ms) | Qrisp Q / CNOT / Param | Qrisp Time (ms) |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| `bell` (`entanglement.c`) | 3 / 3 / 0 | 25.7 (1.3 backend) | 2 / 1 / 0 | 2.3 | 2 / 1 / 0 | 5.6 |
| `add_4` (mod in-place) | 28 / 188 / 196 | 24.0 (1.0 backend) | 9 / 64 / 56 T | 5.1 | 8 / 44 / 48 Rz | 23.9 |
| `add_8` (mod in-place) | 16 / 848 / 980 | 21.9 (1.0 backend) | 17 / 128 / 112 T | 6.6 | 16 / 184 / 164 Rz | 66.8 |
| `add_12` (mod in-place) | 60 / 6,132 / 7,084 | 23.2 (1.3 backend) | 25 / 192 / 168 T | 7.9 | 24 / 420 / 344 Rz | 124.8 |
| `add_16` (mod in-place) | 32 / 7,456 / 8,680 | 27.1 (2.7 backend) | 33 / 256 / 224 T | 9.5 | 32 / 752 / 588 Rz | 206.4 |
| `mul_4` (8-bit out) | 32 / 5,288 / 6,160 | 22.9 (1.0 backend) | 16 / 880 / 1,064 Rz | 64.6 | 17 / 359 / 306 Rz | 113.5 |
| `mul_8` (16-bit out) | 48 / 70,288 / 81,984 | 32.8 (3.7 backend) | 32 / 6,624 / 7,888 Rz | 493.0 | 33 / 1,903 / 1,678 Rz | 876.8 |
| `phase_oracle_sq9` (`x*x==9`) | 19 / 10,030 / 11,676 | 22.5 (1.2 backend) | 16 / 1,938 / 2,311 Rz | 126.6 | 13 / 484 / 220T+277Rz | 196.3 |
| `grover_16` (`find.c`, no-tbl) | 18 / 30,156 / 35,112 | 24.7 (1.3 backend) | 16 / 5,856 / 6,978 Rz | 359.7 | 13 / 1,494 / 660T+876Rz | 651.0 |
| `qpe_8` (`phase_estimation.c`) | 11 / **184** / 0 (`192 Rz`) | 52.1 (1.0 backend) | 9 / 590 / 849 Rz | 124.7 | 9 / 84 / 66 Rz | 75.8 |

*Table 1: Cross-framework metrics over primitive `{cx, h, x, s, sdg, t, tdg, rz}`. CKet Time shows full `cket --emit-ir` + `cket_backend --metrics` wall time, with isolated engine synthesis in parentheses.*

![Cross-framework Primitive Gate Counts and Qubits](figures/v1/fig3_cross_framework_gates.png)

*Figure 3: Primitive CNOT counts (left) and compiled physical qubits (right) across CKet (`--no-tables`), Qiskit `2.6.2`, and Qrisp `0.7.17`.*

![Cross-framework Latency and Ergonomics](figures/v1/fig4_cross_framework_ergonomics.png)

*Figure 4: End-to-end compilation and synthesis latency (left) and self-contained benchmark SLOC (right).*

Three direct conclusions emerge without cherry-picking:

1. **Order-of-Magnitude Synthesis Speed:** Because CKet executes synthesis natively inside compiled C rather than building DAG circuits in Python, end-to-end compilation + synthesis takes `21.9–32.8 ms` on `add_8..mul_8` and `grover_16` (`1.0–3.7 ms` backend only)—**`15.0x` faster than Qiskit (`493.0 ms`) and `26.7x` faster than Qrisp (`876.8 ms`)** on `mul_8`, and **`26.3x` faster than Qrisp (`651.0 ms`)** on `grover_16`.
2. **8-Bit QPE CNOT Efficiency:** On `phase_estimation.c`, CKet emits **`184` CNOTs** and `192` Rz rotations, **`3.2x` fewer CNOTs than Qiskit's `PhaseEstimation` (`590` CNOTs, `849` Rz)** while compiling in `52.1 ms` vs `124.7 ms`. (`examples/entanglement.c` uses `3` qubits / `3` CNOTs instead of `2` / `1` only because it wraps `b ^= 1` in `if (a)`, allocating one coherent branch guard bit.)
3. **Structured Arithmetic Overhead vs Specialized QFT/Cuccaro Generators:** Without truth tables (`--no-tables`), CKet decomposes general C expressions bit-by-bit via V-chain Clifford+T networks rather than specialized Cuccaro adders or QFT multipliers (`RGQFTMultiplier`), yielding higher gate counts on `add_16` (`7,456` CNOT vs Qiskit `256`) and `mul_8` (`70,288` vs `6,624` / `1,903`). Notice two caveats: first, Qiskit/Qrisp QFT adders push precision into arbitrary continuous `Rz` angles (`7,888 Rz` on `mul_8`) that still require heavy fault-tolerant Clifford+T rotation synthesis, whereas CKet arithmetic uses exact Clifford+T (`Rz = 0`). Second, when exact reversible synthesis is permitted on $\le 12$-bit oracles (`find.c` default), CKet shrinks `grover_16` by **`116x`** from `30,156` down to **`258` CNOT / `294` T on `9` qubits**. (`opt1` transpilation reduced Qrisp `grover_16` minimally from `1,494` to `1,482` CNOTs and left Qiskit `grover_16` unchanged at `5,856`.)

### 5.4 IEEE-754 Floating Point, `<math.h>`, and Sparse 1024-Wire Scaling

![IEEE-754 and Sparse Scaling](figures/v1/fig5_ieee754_and_sparse.png)

*Figure 5: Physical qubits and sparse runtime latencies across IEEE-754 `float`/`double` and `<math.h>` kernels (left) and `128–968` physical wire execution scaling (right).*

Neither Qiskit `2.6.2` nor Qrisp `0.7.17` ships built-in IEEE-754 `binary32`/`binary64` `<math.h>` operators (`sqrtf`, `fdim`, `floorf`, `roundf`). Across all 10 IEEE-754 benchmarks (`Suite B`), CKet compiles every kernel table-free within `1024` physical qubits (`float_div`: `313`q, `96.2 ms` synth, `41.3 ms` sparse sim; `float_sqrtf`: `325`q, `144.3 ms` sim; `double_add`: `688`q, `274.0 ms` sim; full `examples/everyday_math_geometry.c`: `934`q, `21.97M` CNOT, `5.51 s` sparse sim). On sparse `uint64_t` chains (`128..960` target logical wires -> `136..968` physical qubits with an `8`-bit `seed`), sparse execution time scales smoothly from **`3.57 ms`** (`136` qubits) to **`23.15 ms`** (`968` physical qubits).

### 5.5 Optimization Level Invariance & Verification Coverage

![Opt Levels and Verification](figures/v1/fig6_opt_levels_and_verification.png)

*Figure 6: Execution runtime stability across `-O0`..`-Os` (left) and aggregate repository verification checks passing cleanly (right).*

Across GCC `-O0`, `-O1`, `-O2`, `-O3`, and `-Os` (`Suite C`, `30` runs), physical qubit counts remain **100% identical** for every tested example (`entanglement`: `3`, `find`: `9`, `phase_estimation`: `11`, `everyday_vector_chain`: `146`, `float_double`: `869`, `everyday_math_geometry`: `934`), and CNOT/T counts match bit-for-bit on five of the six programs (with `everyday_math_geometry` varying by `80` CNOTs out of `21.97M`—`0.00036%`—from GCC constant propagation between `-O0` and `-O1..-Os` while yielding identical runtime measurements). Across all CI and local test gates in `v1.0.0-rc.3`, CKet passes **`415`** native unit tests (`cket_tests`), **`3,667`** multi-optimization example checks (`76` programs x `5` levels), **`68,469`** IEEE-754 checks (`validate_float`), **`320`** everyday-profile runtime checks + **`40`** compile-time rejections + **`36`** full-circuit gate inverses (`validate-everyday-profile.py` across `-O0`/`-O2`), **`89`** sparse 1024-wire checks, ASan/UBSan sanitization, and independent OpenQASM 3 statevector comparison against `QuEST 3.7.0` on GitHub Actions (`13/13` jobs green).

---

## 6. Related Work & Limitations

**Standalone Quantum Languages & Python SDKs:** `Quipper` and `Q#` pioneer functional/imperative circuit generation, while `Silq` enforces automatic uncomputation via `qfree` function annotations in a custom language. `Qrisp` brings `QuantumFloat` and `@auto_uncompute` cleanly into Python, and `Qiskit` dominates gate-level circuit optimization and hardware transpilation. `C/C++` quantum frameworks such as `XACC` and `QCOR` focus on heterogeneous variational runtime dispatch and QASM kernels rather than compiling full ISO C11 types (`struct`/bitfields/IEEE-754/`stdlib`) inside GCC under ownership tracking. Conversely, CKet targets standard C11 with host-CPU control but currently caps physical IR at `1024` qubits, keeps physical QPU routing (`--emit-llvm` QIR), transcendental `<math.h>` (`sin`/`cos`/`exp`/`log`), and `long double`/`_Complex` out of scope, and relies on Cuccaro/QFT backend upgrades in future work to shrink C-semantics arithmetic gate counts.

---

## References

1. A. Barenco et al., "Elementary Gates for Quantum Computation," *Phys. Rev. A* 52, 3457 (1995).
2. C. H. Bennett, "Logical Reversibility of Computation," *IBM J. Res. Dev.* 17(6), 525 (1973).
3. B. Bichsel et al., "Silq: A High-Level Quantum Language with Safe Uncomputation and Intuitive Semantics," *PLDI* (2020).
4. A. W. Cross et al., "OpenQASM 3: A Broader and Deeper Quantum Assembly Language," *ACM TQC* 3(3) (2022).
5. S. A. Cuccaro et al., "A New Quantum Ripple-Carry Addition Circuit," *arXiv:quant-ph/0410184* (2004).
6. A. Javadi-Abhari et al., "Quantum Computing with Qiskit," *arXiv:2405.08810* (2024).
7. T. Jones et al., "QuEST and High Performance Simulation of Quantum Computers," *Sci. Rep.* 9, 10736 (2019).
8. R. Seidel et al., "Qrisp: A Framework for Compilable High-Level Programming of Gate-Based Quantum Computers," *arXiv:2406.14792* (2024).
9. M. Amy et al., "A Meet-in-the-Middle Algorithm for Fast Synthesis of Depth-Optimal Quantum Circuits," *IEEE TCAD* 32(6) (2013).
10. T. Nguyen et al., "Extending C++ for Heterogeneous Quantum-Classical Computing," *QCS* (2021).
11. ISO/IEC 9899:2011 (`C11`) & IEEE Std 754-2019 (`Floating-Point Arithmetic`).
