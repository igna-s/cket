---
title: '|c> (CKet): A Native GCC 11 C11 Compiler for Typed Hybrid Quantum-Classical Computation'
tags:
  - C11
  - GCC plugin
  - quantum computing
  - reversible synthesis
  - ownership types
  - IEEE-754
  - OpenQASM 3
authors:
  - name: Ignacio Schwindt
    affiliation: 1
affiliations:
  - name: Independent Quantum Systems Research
    index: 1
date: 23 November 2026
bibliography: paper.bib
---

# Summary

`|c>` (`CKet`) is an open-source GCC 11 compiler plugin, typed quantum intermediate representation (`cket.qir`), reversible circuit synthesizer, and standalone native runtime that adds a statically checked `quant` type qualifier directly to ISO C11 (`-std=c11`). Instead of building circuit graphs dynamically in Python or inventing an isolated custom syntax, programmers write ordinary C declarations, expressions, IEEE-754 `float` and `double` arithmetic, bounded loops, coherent control branches (`if`/`switch`), structures, arrays, dynamic buffers, and standard `<stdlib.h>`/`<string.h>`/`<stdio.h>` calls over superposed quantum registers. The compiler validates single ownership, read/write borrow disjointness, and automatic Bennett uncomputation before emitting either native ELF binaries linked against a built-in dense/sparse statevector runtime or static OpenQASM 3 and primitive Clifford+T resource reports (`cket_backend --metrics`).

# Statement of Need

Most high-level quantum software development kits fall into two categories: Python metaprogramming libraries such as Qiskit [@JavadiAbhari2024Qiskit] and Qrisp [@Seidel2024Qrisp], or standalone domain-specific functional languages such as Silq [@Bichsel2020Silq]. While Python toolchains streamline algorithmic prototyping and hardware mapping, they construct circuits dynamically at Python runtime and lack native C11 semantics for integer promotions, bitfields, memory ownership, or IEEE-754 floating-point representations. Existing C++ quantum frameworks including QCOR [@Nguyen2021QCOR] focus primarily on heterogeneous kernel offloading and pulse/QASM bindings rather than compiling full general-purpose C expressions with type-checked reversible uncomputation. `|c>` addresses systems and scientific C programmers who require strict C11 promotion fidelity, clean automatic ancilla uncomputation, zero Python runtime dependencies, and static verifiability within an industrial compiler pipeline.

# State of the Field

`Qiskit` provides deep transpiler optimization passes and modular circuit libraries (`CDKMRippleCarryAdder`, `RGQFTMultiplier`), while `Qrisp` contributes high-level `QuantumFloat` abstractions and scope-based `@auto_uncompute`. `Silq` established language-level uncomputation safety via `qfree` function semantics, and `OpenQASM 3` [@Cross2022OpenQASM3] standardizes portable hybrid gate assembly. `|c>` occupies a complementary niche: it compiles an explicit C11 + everyday C profile directly inside GCC 11's GIMPLE pass, bridges native C control flow with typed reversible IR, adds IEEE-754 binary32/binary64 `<math.h>` synthesis absent from Qiskit and Qrisp, and cross-checks static exports against QuEST [@Jones2019QuEST].

# Software Design and Empirical Highlights

CKet (`v1.0.0-rc.3`) spans five modular subsystems in `src/`:

1. **Compiler Driver & GCC 11 Plugin (`src/cket.c`, `src/cket_plugin.cpp`, `src/quantum_*.inc`):** Invokes `gcc-11` over single or multi-translation-unit programs, honors C integer promotions and `volatile` lowering markers, sequences multi-argument `measure()` calls deterministically left-to-right, and enforces `Core-CKet` linear ownership (`Owned`, `BorrowedConst`, `BorrowedMut`, `Moved`, `Observed`), alias-free coherent `if`, and hardened Wave 2 C library adapters (`qsort`, `bsearch`, `strtok`, `snprintf`, `sscanf`).
2. **IR Verifier & Synthesis Engine (`src/engine/verify.c`, `quantum.c`, `arithmetic.inc`, `float_arithmetic.inc`):** Verifies zero residual dependencies, proven non-zero divisors (128-bit divider scratch), and branch interval bounds prior to reversible gate synthesis.
3. **Decomposed Clifford+T Metrics (`cket_backend --metrics`):** Decomposes Toffolis, open controls, multi-controlled `X`/`H`/`PHASE` gates via Barenco clean-ancilla V-chains [@Barenco1995Gates] into `{cx, h, x, s, t, rz}` primitives, reporting physical qubits and monotonic synthesis timing in `cket.metrics.v1` JSON.
4. **Native Hybrid Runtime & Dual Simulator (`src/cket_runtime.c`, `simulator.c`, `sparse_simulator.inc`):** Executes host CPU control flow natively alongside an internal dense simulator (up to 24 physical qubits) or an opt-in sparse simulator (`CKET_SIMULATOR=sparse`) scaling up to 1024 physical qubits.

In reproducible empirical benchmarks comparing `|c>` (`v1.0.0-rc.3`) against Qiskit `2.6.2` and Qrisp `0.7.17` on a shared primitive gate set, CKet compiles arithmetic and search kernels end-to-end in `21.9–52.1 ms` (up to `26.7x` faster synthesis than Qrisp on 8-bit multiplication and `15.0x` faster than Qiskit), achieves `3.2x` fewer CNOTs than Qiskit on 8-bit QPE (`184` vs `590`), synthesizes table-free 64-bit integer operations (`div w=64` in `450` qubits), runs IEEE-754 geometry (`everyday_math_geometry.c`, `934` qubits) cleanly, and executes sparse 968-qubit circuits in `23.15 ms`. Conversely, on pure integer arithmetic without lookup tables, specialized Cuccaro/QFT generators in Qiskit and Qrisp emit fewer primitive CNOTs than CKet's general clean-ancilla V-chain Clifford+T decomposition, illustrating a clean synthesis-speed vs circuit-specialization tradeoff.

# Verification and Availability

`CKet` is released under the MIT License at `https://github.com/igna-s/cket`. The repository includes automated test suites passing `415` native unit and property checks, `3,667` example checks across `-O0`, `-O1`, `-O2`, `-O3`, and `-Os`, `68,469` IEEE-754 checks (`validate_float`), `320` everyday-profile checks and `40` compile-time rejections (`validate-everyday-profile.py`), `89` sparse 1024-wire checks, ASan/UBSan sanitizer runs, and independent OpenQASM 3 statevector verification using `QuEST 3.7.0`. Physical QPU routing, LLVM QIR generation, and transcendental `<math.h>` routines remain documented future extensions.

# References
