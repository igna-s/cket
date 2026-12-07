# `Core-CKet`: Formal Type System, Ownership Discipline, and Operational Semantics

> **Purpose & Scope:** This specification defines **`Core-CKet`**, the typed core calculus targeted
> by the `|c>` (`CKet`) GCC 11 compiler frontend when emitting `cket.qir` IR for reversible
> synthesis. It formalizes the ownership, borrowing, alias-freedom, and Bennett uncomputation
> invariants enforced jointly by [src/cket_plugin.cpp](../src/cket_plugin.cpp),
> [src/engine/verify.c](../src/engine/verify.c), and
> [src/engine/quantum.c](../src/engine/quantum.c). Section 5 explicitly delineates the formal
> boundary between `Core-CKet` and the empirical GCC 11 integration layer.

______________________________________________________________________

## 1. Abstract Syntax

### 1.1 Types and Ownership States

```text
w      ∈ {1, 8, 16, 32, 64}                (bit widths)
qbase  ::= qbool | quint(w) | qsint(w) | qf32 | qf64
τ_c    ::= void | bool | int(w) | uint(w) | ptr(τ_c)
τ_q    ::= quant qbase | quant τ_q[n]
ρ_q    ::= quant const qbase* | quant qbase*         (quantum borrows)
τ      ::= τ_c | τ_q | ρ_q
```

Every live quantum identifier `x ∈ Dom(Δ)` maps to an ownership and physical state descriptor:

```text
ω ::= Owned(w, dep_set, clean_mask)
    | BorrowedConst(owner)
    | BorrowedMut(owner)
    | Moved
    | Observed(c_val?)
    | HistoryRetained
```

Here:

- `dep_set` tracks live target identifiers `y` whose current reversible definition reads `x`
  (preventing premature mutation or release of `x` while `y`'s inverse still needs `x`).
- `clean_mask` over-approximates wires statically guaranteed to be in basis zero (`basis_known`,
  `uniform_lower..upper`, or symbolic interval `[lo, hi]`).

### 1.2 Expressions and Statements

Classical expressions `e_c` evaluate purely on the host CPU. Pure quantum expressions `e_q` are
total over their statically verified domain and side-effect free:

```text
v      ::= true | false | n ∈ Z | r ∈ IEEE754
e_q    ::= x | v | x[i_c] | uop e_q | e_q1 bop e_q2
         | e_q ? e_q1 : e_q2 | (qbase) e_q
         | superposition(lo_c, hi_c)          (range-restricted power-of-2 init)

s      ::= skip | s1 ; s2
         | τ_c x_c = e_c
         | quant qbase x = e_q | quant qbase x = superposition(lo_c, hi_c)
         | quant qbase x = y                   (linear ownership move)
         | x ⊕= e_q                            (reversible in-place: +=, -=, ^=)
         | x = e_q                             (fresh or history-tracked reassignment)
         | if (e_q) { s1 } else { s2 }         (coherent branch)
         | if (e_q) phase(θ_c)                 (controlled relative phase)
         | for_c (i_c = 0; i_c < K_c; ++i_c) s (statically bounded classical unroll)
         | τ_c r = measure(x)                  (projective observation)
         | reset(x)                            (disentangled / checked zero clear)
         | f(args...)                          (bounded call preserving borrows)
         | return e                            (exit checking zero uncleaned owners)
```

Note that `CKet` supports IEEE-754 `float` (`qf32`) and `double` (`qf64`) arithmetic and reversible
`<math.h>` primitives inside `e_q`, compiled to structural IEEE-754 unpack/align/round/pack gate
networks without measurement.

______________________________________________________________________

## 2. Static Typing, Ownership, and Borrowing Judgments

Expressions preserve purity under type context `Γ` and quantum capability environment `Δ`:

```text
Γ; Δ ⊢_q e_q : τ_q ⊣ fv(e_q)          Γ; Δ ⊢ s ⊣ Δ'
```

### 2.1 Expression Typing and No-Implicit-Escape

1. **`T-VarRead`:** If `Δ(x) ∈ {Owned(w, ...), BorrowedConst(p), BorrowedMut(p)}` with readable
   parent `p`, then `Γ; Δ ⊢_q x : τ_q ⊣ {x}`. Variables in state `Moved` or `HistoryRetained` after
   destructive overwrite cannot be read without explicit restoration or borrowing.

1. **`T-NoImplicitCPU`:** Classical expressions satisfy `fv(e_c) ∩ Dom_q(Γ) = ∅`. Mixing a quantum
   expression into a classical context requires explicit `measure(x)`. Folded tautologies such as
   `x * 0` or `x - x` retain `fv(e_q) = {x}` until explicit observation or `reset`
   ([tests/test_native.c](../tests/test_native.c) L183–L184).

1. **`T-DivZeroSafety` and `T-ShiftSafety`:** For `e1 / e2` or `e1 % e2`, interval and branch
   verification (`src/engine/arithmetic.inc`) must prove `0 ∉ ⟦e2⟧_Δ` on every reachable control arm
   (and exclude `INT_MIN / -1` for signed widths). For `e1 << e2`, `0 ≤ ⟦e2⟧_Δ < w`.

### 2.2 Ownership, Moves, and Borrowing Statements

1. **`T-Move` (`quant qbase y = x`):** Requires `Δ(x) = Owned(w, ∅, ...)`, i.e., `x` has no live
   dependents or active borrows. Transitions `Δ' = Δ[x ↦ Moved, y ↦ Owned(w, ∅, ...)]`. Because
   physical wires move cleanly without allocation or copying, no cloning occurs.

1. **`T-Borrow` (`f(..., &x)` / pointer borrow):**

   - Shared read-only borrow (`quant const T*`) permits multiple concurrent `BorrowedConst` aliases
     while suspending mutable writes to `x` across the call scope.
   - Mutable borrow (`quant T*`) requires `x` to be `Owned` with zero active borrows or dependents,
     and enforces pairwise disjointness across arguments (`src/engine/verify.c`,
     [tests/test_native.c](../tests/test_native.c) checks against overlapping mutable pointer
     parameters).
   - Quantum pointers and references cannot escape to classical storage, global variables, or
     surviving outer lifetimes after the owner is reset or moved.

1. **`T-Compute` (`quant T y = e_q`):** Requires `fv(e_q)` all `Owned` or `Borrowed*`, with
   `y ∉ fv(e_q)`. Allocates target register `y` in `|0⟩`, computes `|x⟩|0⟩ ↦ |x⟩|f(x)⟩`, marks `y`
   as reversibly dependent on each `z ∈ fv(e_q)`, and appends `y` to each `z`'s `dep_set`.

1. **`T-InPlace` (`x ⊕= e_q`):** Requires `Δ(x) = Owned(w, ∅, ...)` (cannot invalidate existing
   dependents' inverses without saving history or rejecting) and requires `x ∉ fv(e_q)` for linear
   arithmetic shifts (no destructive self-aliasing such as `x ^= x`).

1. **`T-CoherentIf` (`if (e_q) { s1 } else { s2 }`):** All three conditions must hold
   simultaneously:

   - *(Purity)* `has_measure(e_q) = false` and neither `s1` nor `s2` performs `measure`, classical
     I/O (`printf`), classical host mutation (`i++`, `n--`), inline assembly, or unbounded control
     flow (`while(q)`, backward `goto`).
   - *(Control-Target Disjointness)* For every gate emitted inside `s1`, `s2` targeting wire set
     `W_t`, the control wires `W_c` backing `e_q` satisfy `W_c ∩ W_t = ∅`. If an outer variable
     mutated in `s1` would alter `e_q` mid-branch, `CKet` either preserves the condition in a fresh
     uncomputed predicate wire `c_tmp = (e_q)` or rejects any self-aliasing gate in `qc_emit`
     (`a quantum control aliases its target`).
   - *(Uniform Phase & Clean Temporaries)* Local scratch wires introduced inside `s1` or `s2` are
     uncomputed inside the same control guard before releasing control.

1. **`T-MeasureAndReset`:**

   - `measure(x)`: requires `x` readable; projects `x`'s physical wires in the computational basis,
     records classical value `c ∈ Z` in `σ`, and updates `x ↦ Observed(c)` (collapsing `x` to a
     known computational basis state and freeing inverse dependents cleanly once observed).
   - `reset(x)`: clears `x`'s wires via disentangled uncomputation if `x`'s reversible history is
     clean, or via projective basis collapse plus deterministic `X` reset to `|0⟩` if statically
     proven separable (`basis_known` or post-measurement boundary); rejects `reset` on entangled
     read-only borrows.
   - `return`: requires every local `Owned` variable not transferred via return to be either
     `Moved`, `Observed`, `Reset`, or cleanly `AutoCleanZero`-uncomputed.

______________________________________________________________________

## 3. Big-Step Operational Semantics

Program configurations have the form `⟨σ, ρ, H⟩`, where:

- `σ : Vars_c ⇀ Val_c` is the classical host store.
- `ρ ∈ D(H_phys)` is the density operator over allocated physical qubits `W = {q_0, ..., q_{N-1}}`
  (initial state zero across `N` qubits, `N ≤ 1024`).
- `H = [(id_k, U_k†)]` is the reversible uncomputation trace stack of derived temporaries and
  history words.

Core semantic transitions (`⇓`):

1. **`E-Compute` (`quant T y = e_q`):** With clean ancilla wires `W_a` initialized to zero
   (`W_a ∩ W_live = ∅`), let `U_{e_q}` be the synthesized reversible circuit implementing:

   ```text
   U_{e_q} (|s⟩_{fv(e_q)} ⊗ |0⟩_y ⊗ |0⟩_{W_a}) = |s⟩_{fv(e_q)} ⊗ |⟦e_q⟧(s)⟩_y ⊗ |0⟩_{W_a}
   ```

   Then `ρ' = U_{e_q} ρ U_{e_q}†`, returning `W_a` to the free pool (`qc_free_wires`) and pushing
   `(y, U_{e_q}†)` onto `H`.

1. **`E-AutoUncompute`:** When an `auto_clean_zeros` temporary `t` leaves its final dependent read
   with zero remaining external entanglement on its value, the compiler applies the recorded inverse
   `U_t†`:

   ```text
   ρ' = (I ⊗ U_t†) ρ (I ⊗ U_t)
   ```

   restoring `t`'s physical wires directly to `|0⟩` with zero measurement and zero ancilla leak.

1. **`E-CoherentIf`:** Evaluate pure predicate wire `p = ⟦e_q⟧` into a clean temporary bit `W_p`
   (`E-Compute`), execute `s1` controlled positively on `|1⟩_{W_p}`, execute `s2` controlled
   negatively on `|0⟩_{W_p}`, and uncompute `W_p` (`E-AutoUncompute`). Global phases inside `s1` or
   `s2` become controlled diagonal `PHASE(θ)` rotations conditioned on `W_p`, turning global phase
   differences into observable relative interference.

1. **`E-Measure`:** For register `x` spanning `w` physical wires, let `Π_v = |v⟩⟨v|_x ⊗ I_rest` for
   `v ∈ {0, ..., 2^w - 1}`. Outcome `v` is sampled with Born probability `p(v) = Tr(Π_v ρ)`, and
   post-measurement state transitions to `ρ' = (Π_v ρ Π_v) / p(v)` with `σ' = σ[r ↦ v]`.

______________________________________________________________________

## 4. Metatheory & Proof Sketches

### Theorem 1 (No-Cloning and Alias-Free Controlled Unitarity)

*If `Γ; Δ ⊢ s ⊣ Δ'` holds under `Core-CKet`, then:*

1. *(No-Cloning)* No operation duplicates an arbitrary unknown quantum state `|ψ⟩_x` into two
   disjoint live computational registers `|ψ⟩_x ⊗ |ψ⟩_y` (computational-basis entanglement
   `α|00⟩ + β|11⟩` via CNOT copy is permitted, whereas independent cloning `|ψ⟩ ↦ |ψ⟩ ⊗ |ψ⟩` is
   unexpressible).
1. *(Well-Formed Controlled Unitaries)* Every reversible statement inside a quantum control scope
   implements a unitary transformation on live registers, and no emitted multi-controlled gate ever
   allows any control wire `c ∈ mask(g)` to coincide with its target wire `t = target(g)`.

**Proof Sketch.**

- *(Part 1)* Only three mechanisms bind a second variable from an existing quantum value `x`:
  `T-Move`, `T-Borrow`, and `T-Compute` (`quant T y = x`). `T-Move` transfers physical wire
  identities linearly (`x ↦ Moved`) without emitting gates or allocating qubits. `T-Borrow` creates
  a statically scoped alias to the *same* underlying wires, prohibiting concurrent disjoint writes.
  `T-Compute` computes in the computational basis `|b⟩|0⟩ ↦ |b⟩|b⟩` (bitwise CNOT fanout), which
  yields coherent entanglement `∑_b α_b |b⟩|b⟩` rather than factorized state `|ψ⟩ ⊗ |ψ⟩`; a
  subsequent `reset(x)` fails unless `x` is uncomputed back to zero or explicitly observed,
  preventing hidden collapse from simulating non-linear cloning.
- *(Part 2)* By `T-CoherentIf` and `T-Compute`, derived control predicates allocate onto fresh wires
  disjoint from mutated targets (`W_c ∩ W_t = ∅`), and `T-InPlace` rejects self-modifying target
  aliases (`x ∉ fv(e_q)`). At gate emission (`src/engine/quantum.c` `qc_emit`), a structural check
  enforces `!qc_mask_test(mask, target)` on every emitted gate, aborting compilation on violation.
  Projective measurement is forbidden inside `T-CoherentIf`, keeping branch bodies strictly unitary.
  QED.

### Theorem 2 (Clean Ancilla Uncomputation and Garbage-Free Exit)

*Suppose every arithmetic primitive `f ∈ {+, -, *, /, %, <<, <, float/double ops}` synthesizes into
a clean reversible subcircuit `U_f |x⟩|0⟩|0⟩_{W_a} = |x⟩|f(x)⟩|0⟩_{W_a}` over verified domain inputs
(`qc_verify`). Then for every well-typed terminating `Core-CKet` program `Γ; ∅ ⊢ P ⊣ Δ_end`:*

1. Every temporary ancilla register allocated for sub-expressions or `auto_clean_zeros` returns to
   `|0⟩^{⊗ k}` before register release (`qrelease`) without measurement.
1. At normal program exit (`return`), the state on all unmeasured ancillary wires is separable `|0⟩`
   (zero leftover garbage entanglement).

**Proof Sketch.** By structural induction on `E-Compute`, `E-CoherentIf`, and `E-AutoUncompute`:

1. Atomic arithmetic synthesis (`src/engine/arithmetic.inc`, `float.inc`) uncomputes internal
   carry/quotient scratch wires explicitly in reverse topological order (`quncompute` / mirror
   gates), preserving only the requested target bits (`|x⟩|y⟩|0⟩_{W_a}`).
1. Compound expressions emit fresh `auto_clean_zeros` temporaries only from live readable operands
   (`T-Compute`). Because `dep_set` forbids mutating or releasing any input `z ∈ fv(t)` before `t`'s
   inverse `U_t†` executes (`E-AutoUncompute`), `U_t†` always observes all inputs in the identical
   computational basis state from which `t` was computed, restoring `t` cleanly to `|0⟩`.
1. Upon function or scope exit, `T-MeasureAndReset` guarantees every user-declared owner has been
   explicitly measured, moved out, or reset. Intermediate scratch wires thus remain in state zero
   with zero residual garbage entanglement. This property is checked independently on finite domains
   by full gate inversion in
   [`scripts/validate-everyday-profile.py`](../scripts/validate-everyday-profile.py)
   (`complete_gate_inverses`) and per-instruction symbolic checks in `src/engine/verify.c`. QED.

______________________________________________________________________

## 5. Formal Boundary with the GCC 11 Frontend

To remain completely transparent in scholarly evaluation, **Table 1** distinguishes invariants
proved by `Core-CKet` + `src/engine/verify.c` from behaviors validated empirically at the GCC 11
integration layer:

| Guarantee Layer                                 | Formal / Constructive Proof Scope                                                                                                                                                    | Empirical Verification Scope (Outside `Core-CKet` Proof)                                                                                    |
| :---------------------------------------------- | :----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- | :------------------------------------------------------------------------------------------------------------------------------------------ |
| **Quantum Ownership, Borrows, Moves**           | Enforced statically in compiler passes (`quantum_semantics.inc`, `quantum_frontend.inc`) and verified instruction-by-instruction in `verify.c`                                       | Exercised by 415+ native compiler checks (`test_native.c`) and 40+ rejected negative profiles (`validate-everyday-profile.py`)              |
| **Reversible Synthesis & Ancilla Cleanliness**  | Clean V-chain / structured arithmetic decomposition + dependency-checked Bennett uncomputation (`quantum.c`, `arithmetic.inc`, `float.inc`)                                          | Gate-by-gate full unitary inversion back to zero across 36 trace checkpoints (`O0`/`O2`) and 68,469 `validate_float` IEEE-754 checks        |
| **Optimization Pass Invariance (`-O0`..`-Os`)** | No machine-checked proof over GCC GIMPLE/RTL optimization passes; relies on provisional internal `volatile` qualification marker                                                     | Differential compilation and execution testing at `-O0`, `-O1`, `-O2`, `-O3`, `-Os` across all 76 examples + `validate-everyday-profile.py` |
| **C Standard Library Wave 2 Adapters**          | Preconditions validated explicitly (`qsort` direct asc/desc comparators, `bsearch` multiset/superposition tracking, `strtok` non-superposed delimiters, bounded `snprintf`/`sscanf`) | Runtime sparse tests across multiple PRNG seeds and `-O0`/`-O2` + ASan/UBSan (`O1`) regression checks                                       |
| **Independent Statevector Semantics**           | Native dense (up to 24 qubits) and sparse (up to 1024 physical wires) simulators                                                                                                     | External OpenQASM 3 cross-validation against QuEST 3.7.0 in CI (`external-quest-verification` job)                                          |
