#!/usr/bin/env python3
"""Reproducible benchmark suite for CKet v1.0, Qiskit, and Qrisp."""
from __future__ import annotations

import csv
import importlib.metadata
import json
import math
import os
import platform
import statistics
import subprocess
import tempfile
import time
from datetime import datetime, timezone
from pathlib import Path

from qiskit import QuantumCircuit, transpile
from qiskit.circuit.library import (
    CDKMRippleCarryAdder,
    GroverOperator,
    HRSCumulativeMultiplier,
    IntegerComparator,
    MCXGate,
    RGQFTMultiplier,
    phase_estimation,
)
from qrisp import QuantumBool, QuantumFloat, auto_uncompute, cx, h, measure as qmeasure, p, QPE
from qrisp.grover import grovers_alg

ROOT = Path(__file__).resolve().parents[3]
EVIDENCE_DIR = ROOT / "docs" / "paper" / "evidence"
CKET_BIN = ROOT / "build" / "cket"
BACKEND_BIN = ROOT / "build" / "cket_backend"
BASIS_GATES = ["cx", "h", "x", "s", "sdg", "t", "tdg", "rz"]


def sloc_count(code: str) -> int:
    count = 0
    in_block = False
    for raw in code.splitlines():
        line = raw.strip()
        if not line:
            continue
        if in_block:
            if "*/" in line:
                in_block = False
            continue
        if line.startswith("/*"):
            if "*/" not in line:
                in_block = True
            continue
        if line.startswith("//") or line.startswith("#") and not line.startswith("#include"):
            continue
        count += 1
    return count


def timed_median(fn, warmups: int = 1, runs: int = 3):
    result = None
    for _ in range(warmups):
        result = fn()
    times_ms = []
    for _ in range(runs):
        t0 = time.perf_counter()
        result = fn()
        times_ms.append((time.perf_counter() - t0) * 1000.0)
    return statistics.median(times_ms), result


def run_cket_metrics(
    code: str,
    opt: str = "-O0",
    no_tables: bool = True,
    runs: int = 3,
    with_exe: bool = False,
) -> dict:
    env = dict(os.environ, CC=os.environ.get("CC", "gcc-11"), CXX=os.environ.get("CXX", "g++-11"))
    with tempfile.TemporaryDirectory(prefix="cket_bench_") as tmpdir:
        tmp = Path(tmpdir)
        src = tmp / "prog.c"
        ir = tmp / "prog.ir.json"
        exe = tmp / "prog"
        src.write_text(code, encoding="utf-8")

        def compile_ir():
            return subprocess.run(
                [str(CKET_BIN), str(src), "-std=c11", opt, "--emit-ir", "-o", str(ir)],
                env=env,
                capture_output=True,
                text=True,
                timeout=120,
            )

        res_ir = compile_ir()
        if res_ir.returncode != 0:
            return {
                "status": "compile_failed",
                "error": (res_ir.stderr or res_ir.stdout).strip(),
                "sloc": sloc_count(code),
            }

        ir_times = []
        for _ in range(runs):
            t0 = time.perf_counter()
            r = compile_ir()
            ir_times.append((time.perf_counter() - t0) * 1000.0)
            if r.returncode != 0:
                return {
                    "status": "compile_failed",
                    "error": r.stderr.strip(),
                    "sloc": sloc_count(code),
                }

        backend_cmd = [str(BACKEND_BIN), "--metrics", str(ir)]
        if no_tables:
            backend_cmd.append("--no-tables")

        def run_metrics():
            return subprocess.run(backend_cmd, capture_output=True, text=True, timeout=120)

        m_res = run_metrics()
        if m_res.returncode != 0:
            return {
                "status": "limit_exceeded",
                "error": (m_res.stderr or m_res.stdout).strip(),
                "sloc": sloc_count(code),
                "frontend_ir_ms": round(statistics.median(ir_times), 3),
            }

        backend_wall = []
        backend_internal = []
        metrics = json.loads(m_res.stdout)
        for _ in range(runs):
            t0 = time.perf_counter()
            r = run_metrics()
            backend_wall.append((time.perf_counter() - t0) * 1000.0)
            if r.returncode != 0:
                return {
                    "status": "limit_exceeded",
                    "error": r.stderr.strip(),
                    "sloc": sloc_count(code),
                }
            metrics = json.loads(r.stdout)
            backend_internal.append(metrics["synthesis"]["synthesis_ms"])

        out = {
            "status": "ok",
            "sloc": sloc_count(code),
            "qubits": metrics["qubits"]["physical"],
            "logical_peak": metrics["qubits"]["logical_peak"],
            "ancillary_peak": metrics["qubits"]["ancillary_peak"],
            "mcx_clean_ancillas_needed": metrics["qubits"]["mcx_clean_ancillas_needed"],
            "logical_depth": metrics["logical_gates"]["depth"],
            "logical_gates_total": metrics["logical_gates"]["total"],
            "decomposed_cnot": metrics["decomposed"]["cnot"],
            "decomposed_t": metrics["decomposed"]["t_count"],
            "decomposed_rz": metrics["decomposed"]["rz_rotations"],
            "decomposed_h": metrics["decomposed"]["h"],
            "decomposed_x": metrics["decomposed"]["x"],
            "decomposed_s": metrics["decomposed"]["s"],
            "decomposed_toffolis": metrics["decomposed"]["toffoli_basis_toffolis"],
            "decomposed_total_gates": metrics["decomposed"]["total_clifford_t_and_rotations"],
            "frontend_ir_ms": round(statistics.median(ir_times), 3),
            "backend_synthesis_ms": round(statistics.median(backend_internal), 3),
            "synthesis_ms": round(
                statistics.median(ir_times) + statistics.median(backend_internal), 3
            ),
            "backend_wall_ms": round(statistics.median(backend_wall), 3),
        }

        if with_exe:
            c_times = []
            for _ in range(runs):
                t0 = time.perf_counter()
                rc = subprocess.run(
                    [str(CKET_BIN), str(src), "-std=c11", opt, "-o", str(exe)],
                    env=env,
                    capture_output=True,
                    text=True,
                    timeout=120,
                )
                c_times.append((time.perf_counter() - t0) * 1000.0)
                if rc.returncode != 0:
                    out["exe_status"] = "compile_failed"
                    out["exe_error"] = (rc.stderr or rc.stdout).strip()
                    return out

            sim_times = []
            sim_env = dict(env, CKET_SIMULATOR="sparse", CKET_SEED="7")
            # warmup
            subprocess.run([str(exe)], env=sim_env, capture_output=True, timeout=120)
            for _ in range(runs):
                t0 = time.perf_counter()
                rr = subprocess.run(
                    [str(exe)], env=sim_env, capture_output=True, text=True, timeout=120
                )
                sim_times.append((time.perf_counter() - t0) * 1000.0)
                if rr.returncode != 0:
                    out["exe_status"] = "runtime_failed"
                    out["exe_error"] = (rr.stderr or rr.stdout).strip()
                    return out
            out["exe_status"] = "ok"
            out["compile_exe_ms"] = round(statistics.median(c_times), 3)
            out["sim_sparse_ms"] = round(statistics.median(sim_times), 3)
        return out


def c_int_type(w: int) -> tuple[str, str]:
    if w <= 8:
        return "uint8_t", "u"
    if w <= 16:
        return "uint16_t", "u"
    if w <= 32:
        return "uint32_t", "u"
    return "uint64_t", "ULL"


def c_full_max_lit(w: int) -> str:
    if w == 64:
        return "18446744073709551615ULL"
    if w == 32:
        return "4294967295u"
    return f"{(1 << w) - 1}u"


def c_half_max_lit(w: int) -> str:
    val = (1 << (w - 1)) - 1
    return f"{val}ULL" if w > 32 else f"{val}u"


def integer_op_program(op: str, w: int) -> str:
    ctype, _ = c_int_type(w)
    max_lit = c_full_max_lit(w)
    mask_expr = "" if w in (8, 16, 32, 64) else f" & {max_lit}"
    if op in ("add", "sub", "mul"):
        if op == "mul" and w <= 16:
            if w == 16:
                return (
                    "#include <quantum.h>\n#include <stdint.h>\n"
                    "int main(void) {\n"
                    f"    quant uint16_t a = superposition(0, {max_lit});\n"
                    f"    quant uint16_t b = superposition(0, {max_lit});\n"
                    "    quant uint32_t prod = (uint32_t)a * (uint32_t)b;\n"
                    "    quant uint16_t r = (uint16_t)prod;\n"
                    "    measure(r);\n    measure(prod);\n    measure(a);\n    measure(b);\n    return 0;\n}\n"
                )
            expr = "((unsigned)a * (unsigned)b)"
        else:
            expr = {"add": "(a + b)", "sub": "(a - b)", "mul": "(a * b)"}[op]
        return (
            "#include <quantum.h>\n#include <stdint.h>\n"
            "int main(void) {\n"
            f"    quant {ctype} a = superposition(0, {max_lit});\n"
            f"    quant {ctype} b = superposition(0, {max_lit});\n"
            f"    quant {ctype} r = ({ctype})({expr}{mask_expr});\n"
            "    measure(r);\n    measure(a);\n    measure(b);\n    return 0;\n}\n"
        )
    if op in ("div", "mod"):
        half_lit = c_half_max_lit(w)
        cop = "/" if op == "div" else "%"
        return (
            "#include <quantum.h>\n#include <stdint.h>\n"
            "int main(void) {\n"
            f"    quant {ctype} a = superposition(0, {max_lit});\n"
            f"    quant {ctype} d0 = superposition(0, {half_lit});\n"
            f"    quant {ctype} d = ({ctype})(d0 + 1u);\n"
            f"    quant {ctype} r = ({ctype})((a {cop} d){mask_expr});\n"
            "    measure(r);\n    measure(a);\n    reset(d0);\n    return 0;\n}\n"
        )
    if op == "lt":
        return (
            "#include <quantum.h>\n#include <stdint.h>\n"
            "int main(void) {\n"
            f"    quant {ctype} a = superposition(0, {max_lit});\n"
            f"    quant {ctype} b = superposition(0, {max_lit});\n"
            "    quant bool r = (a < b);\n"
            "    measure(r);\n    measure(a);\n    measure(b);\n    return 0;\n}\n"
        )
    if op == "shl":
        s_bits = 3 if w == 4 else (7 if w <= 12 else (15 if w == 16 else (31 if w == 32 else 63)))
        return (
            "#include <quantum.h>\n#include <stdint.h>\n"
            "int main(void) {\n"
            f"    quant {ctype} a = superposition(0, {max_lit});\n"
            f"    quant {ctype} s = superposition(0, {s_bits});\n"
            f"    quant {ctype} r = ({ctype})((a << s){mask_expr});\n"
            "    measure(r);\n    measure(a);\n    measure(s);\n    return 0;\n}\n"
        )
    raise ValueError(op)


def run_suite_a() -> list[dict]:
    rows = []
    for op in ["add", "sub", "mul", "div", "mod", "lt", "shl"]:
        for w in [4, 8, 12, 16, 32, 64]:
            print(f"[Suite A] {op} w={w}...", flush=True)
            res = run_cket_metrics(integer_op_program(op, w), opt="-O0", no_tables=True, runs=3)
            res["suite"] = "integer_scaling"
            res["op"] = op
            res["width"] = w
            rows.append(res)
    return rows


def run_suite_b() -> tuple[list[dict], list[dict]]:
    float_cases = {
        "float_add": (
            "#include <quantum.h>\nint main(void){\n"
            "    quant bool c = superposition(0, 1);\n"
            "    quant float a = c ? 1.5f : -2.25f, b = 0.5f, r = a + b;\n"
            "    measure(r); measure(c); reset(a); reset(b); return 0;\n}\n"
        ),
        "float_mul": (
            "#include <quantum.h>\nint main(void){\n"
            "    quant bool c = superposition(0, 1);\n"
            "    quant float a = c ? 3.0f : -1.5f, b = c ? 4.0f : 2.0f, r = a * b;\n"
            "    measure(r); measure(c); reset(a); reset(b); return 0;\n}\n"
        ),
        "float_div": (
            "#include <quantum.h>\nint main(void){\n"
            "    quant bool c = superposition(0, 1);\n"
            "    quant float a = c ? 3.0f : 9.0f, r = a / 2.0f;\n"
            "    measure(r); measure(c); reset(a); return 0;\n}\n"
        ),
        "float_sqrtf": (
            "#include <math.h>\n#include <quantum.h>\nint main(void){\n"
            "    quant bool c = superposition(0, 1);\n"
            "    quant float a = c ? 4.0f : 9.0f, r = sqrtf(a);\n"
            "    measure(r); measure(c); reset(a); return 0;\n}\n"
        ),
        "float_fmin_fmax_fdim": (
            "#include <math.h>\n#include <quantum.h>\nint main(void){\n"
            "    quant bool c = superposition(0, 1);\n"
            "    quant float a = c ? 3.0f : -1.5f, b = c ? 4.0f : 2.0f;\n"
            "    quant float r = fdimf(fmaxf(a, b), fminf(a, b));\n"
            "    measure(r); measure(c); reset(a); reset(b); return 0;\n}\n"
        ),
        "float_floor_round": (
            "#include <math.h>\n#include <quantum.h>\nint main(void){\n"
            "    quant bool c = superposition(0, 1);\n"
            "    quant float a = c ? -1.25f : 2.75f;\n"
            "    quant float r = floorf(a) + roundf(a);\n"
            "    measure(r); measure(c); reset(a); return 0;\n}\n"
        ),
        "double_add": (
            "#include <quantum.h>\nint main(void){\n"
            "    quant bool c = superposition(0, 1);\n"
            "    quant double a = c ? 3.25 : 1.75, r = a + 2.5;\n"
            "    measure(r); measure(c); reset(a); return 0;\n}\n"
        ),
        "double_mul": (
            "#include <quantum.h>\nint main(void){\n"
            "    quant bool c = superposition(0, 1);\n"
            "    quant double a = c ? 3.25 : 1.75, r = a * 2.0;\n"
            "    measure(r); measure(c); reset(a); return 0;\n}\n"
        ),
    }
    float_rows = []
    for name, src in float_cases.items():
        print(f"[Suite B float] {name}...", flush=True)
        r = run_cket_metrics(src, opt="-O2", no_tables=True, runs=3, with_exe=True)
        r["suite"] = "ieee754"
        r["name"] = name
        float_rows.append(r)

    for ex_name in ["float_double", "everyday_math_geometry"]:
        print(f"[Suite B example] {ex_name}...", flush=True)
        src = (ROOT / "examples" / f"{ex_name}.c").read_text(encoding="utf-8")
        r = run_cket_metrics(src, opt="-O2", no_tables=True, runs=3, with_exe=True)
        r["suite"] = "ieee754"
        r["name"] = f"example_{ex_name}"
        float_rows.append(r)

    sparse_rows = []
    for target_wires in [128, 256, 512, 768, 960]:
        n_words = target_wires // 64
        print(f"[Suite B sparse] target_wires={target_wires} ({n_words} x uint64_t)...", flush=True)
        src = (
            "#include <quantum.h>\n#include <stdint.h>\nint main(void) {\n"
            "    quant uint8_t seed = superposition(0, 15);\n"
            f"    quant uint64_t w[{n_words}] = {{0}};\n"
            "    w[0] ^= (uint64_t)seed;\n"
            "    reset(seed);\n"
            f"    for (int i = 1; i < {n_words}; ++i)\n"
            "        w[i] ^= (w[i - 1] ^ ((uint64_t)i * 0x9e3779b9ULL));\n"
            f"    uint64_t got = measure(w[{n_words - 1}]);\n"
            f"    for (int i = 0; i < {n_words - 1}; ++i) reset(w[i]);\n"
            "    return got == 0xffffffffffffffffULL;\n}\n"
        )
        r = run_cket_metrics(src, opt="-O2", no_tables=True, runs=3, with_exe=True)
        r["suite"] = "sparse_wires"
        r["target_logical_wires"] = target_wires
        r["n_words"] = n_words
        sparse_rows.append(r)
    return float_rows, sparse_rows


def run_suite_c() -> list[dict]:
    ex_names = [
        "entanglement",
        "find",
        "phase_estimation",
        "float_double",
        "everyday_vector_chain",
        "everyday_math_geometry",
    ]
    rows = []
    for ex_name in ex_names:
        src = (ROOT / "examples" / f"{ex_name}.c").read_text(encoding="utf-8")
        for opt in ["-O0", "-O1", "-O2", "-O3", "-Os"]:
            print(f"[Suite C] {ex_name} {opt}...", flush=True)
            r = run_cket_metrics(src, opt=opt, no_tables=False, runs=3, with_exe=True)
            r["suite"] = "opt_levels"
            r["example"] = ex_name
            r["opt"] = opt
            rows.append(r)
    return rows


def qiskit_transpile_metrics(build_fn, source_code: str, runs: int = 3) -> dict:
    def compile_opt(opt_level: int):
        qc = build_fn()
        return transpile(qc, basis_gates=BASIS_GATES, optimization_level=opt_level)

    med_ms, tr0 = timed_median(lambda: compile_opt(0), warmups=1, runs=runs)
    tr1 = compile_opt(1)
    ops0 = tr0.count_ops()
    ops1 = tr1.count_ops()
    cnot0 = int(ops0.get("cx", 0))
    t0 = int(ops0.get("t", 0) + ops0.get("tdg", 0))
    rz0 = int(ops0.get("rz", 0))
    h0 = int(ops0.get("h", 0))
    x0 = int(ops0.get("x", 0))
    s0 = int(ops0.get("s", 0) + ops0.get("sdg", 0))
    return {
        "status": "ok",
        "sloc": sloc_count(source_code),
        "qubits": int(tr0.num_qubits),
        "decomposed_cnot": cnot0,
        "decomposed_t": t0,
        "decomposed_rz": rz0,
        "decomposed_h": h0,
        "decomposed_x": x0,
        "decomposed_s": s0,
        "decomposed_total_gates": cnot0 + t0 + rz0 + h0 + x0 + s0,
        "depth": int(tr0.depth()),
        "synthesis_ms": round(med_ms, 3),
        "opt1_cnot": int(ops1.get("cx", 0)),
        "opt1_depth": int(tr1.depth()),
    }


def qrisp_transpile_metrics(build_qs_fn, source_code: str, runs: int = 3) -> dict:
    def compile_opt(opt_level: int):
        qc = build_qs_fn().compile().to_qiskit()
        return transpile(qc, basis_gates=BASIS_GATES, optimization_level=opt_level)

    med_ms, tr0 = timed_median(lambda: compile_opt(0), warmups=1, runs=runs)
    tr1 = compile_opt(1)
    ops0 = tr0.count_ops()
    ops1 = tr1.count_ops()
    cnot0 = int(ops0.get("cx", 0))
    t0 = int(ops0.get("t", 0) + ops0.get("tdg", 0))
    rz0 = int(ops0.get("rz", 0))
    h0 = int(ops0.get("h", 0))
    x0 = int(ops0.get("x", 0))
    s0 = int(ops0.get("s", 0) + ops0.get("sdg", 0))
    return {
        "status": "ok",
        "sloc": sloc_count(source_code),
        "qubits": int(tr0.num_qubits),
        "decomposed_cnot": cnot0,
        "decomposed_t": t0,
        "decomposed_rz": rz0,
        "decomposed_h": h0,
        "decomposed_x": x0,
        "decomposed_s": s0,
        "decomposed_total_gates": cnot0 + t0 + rz0 + h0 + x0 + s0,
        "depth": int(tr0.depth()),
        "synthesis_ms": round(med_ms, 3),
        "opt1_cnot": int(ops1.get("cx", 0)),
        "opt1_depth": int(tr1.depth()),
    }


def run_suite_d() -> list[dict]:
    rows = []

    def add_row(bench: str, fw: str, variant: str, data: dict):
        d = dict(data)
        d.update(
            {"suite": "cross_framework", "benchmark": bench, "framework": fw, "variant": variant}
        )
        rows.append(d)

    # 1. Bell
    cket_bell = (ROOT / "examples" / "entanglement.c").read_text(encoding="utf-8")
    qiskit_bell_src = (
        "qc = QuantumCircuit(2, 2)\n" "qc.h(0)\n" "qc.cx(0, 1)\n" "qc.measure([0, 1], [0, 1])"
    )

    def build_qiskit_bell():
        qc = QuantumCircuit(2, 2)
        qc.h(0)
        qc.cx(0, 1)
        qc.measure([0, 1], [0, 1])
        return qc

    qrisp_bell_src = (
        "a = QuantumBool(); b = QuantumBool()\n" "h(a); cx(a, b)\n" "qmeasure(a); qmeasure(b)"
    )

    def build_qrisp_bell():
        a = QuantumBool()
        b = QuantumBool()
        h(a)
        cx(a, b)
        qmeasure(a)
        qmeasure(b)
        return a.qs

    print("[Suite D] bell...", flush=True)
    add_row("bell", "cket", "static_c", run_cket_metrics(cket_bell, opt="-O0", no_tables=True))
    add_row(
        "bell", "qiskit", "circuit", qiskit_transpile_metrics(build_qiskit_bell, qiskit_bell_src)
    )
    add_row("bell", "qrisp", "qbool", qrisp_transpile_metrics(build_qrisp_bell, qrisp_bell_src))

    # 2. Integer addition w = 4, 8, 12, 16 (modular in-place vs out-of-place documented)
    for w in [4, 8, 12, 16]:
        print(f"[Suite D] add_{w}...", flush=True)
        ctype, _ = c_int_type(w)
        max_lit = c_full_max_lit(w)
        mask_expr = "" if w in (8, 16) else f" & {max_lit}"
        cket_add = (
            "#include <quantum.h>\n#include <stdint.h>\nint main(void) {\n"
            f"    quant {ctype} a = superposition(0, {max_lit});\n"
            f"    quant {ctype} b = superposition(0, {max_lit});\n"
            f"    a = ({ctype})((a + b){mask_expr});\n"
            "    measure(a); measure(b); return 0;\n}\n"
        )
        add_row(
            f"add_{w}", "cket", "inplace_mod", run_cket_metrics(cket_add, opt="-O0", no_tables=True)
        )

        qiskit_add_src = (
            f"qc = QuantumCircuit({2 * w})\n"
            f"qc.h(range({2 * w}))\n"
            f"qc.compose(CDKMRippleCarryAdder({w}, kind='fixed'), range({2 * w}), inplace=True)"
        )

        def make_qk_add(bits=w):
            def fn():
                adder = CDKMRippleCarryAdder(bits, kind="fixed")
                qc = QuantumCircuit(adder.num_qubits)
                qc.h(range(2 * bits))
                qc.compose(adder, range(adder.num_qubits), inplace=True)
                return qc

            return fn

        add_row(
            f"add_{w}",
            "qiskit",
            "cdkm_fixed",
            qiskit_transpile_metrics(make_qk_add(), qiskit_add_src),
        )

        qrisp_add_src = (
            f"a = QuantumFloat({w}); b = QuantumFloat({w})\n"
            "for q in a: h(q)\n"
            "for q in b: h(q)\n"
            "a += b"
        )

        def make_qr_add(bits=w):
            def fn():
                a = QuantumFloat(bits)
                b = QuantumFloat(bits)
                for q in a:
                    h(q)
                for q in b:
                    h(q)
                a += b
                return a.qs

            return fn

        add_row(
            f"add_{w}",
            "qrisp",
            "qfloat_inplace",
            qrisp_transpile_metrics(make_qr_add(), qrisp_add_src),
        )

    # 3. Integer multiplication w = 4 (8-bit out), w = 8 (16-bit out)
    for w in [4, 8]:
        out_bits = 2 * w
        print(f"[Suite D] mul_{w}...", flush=True)
        ctype_in, _ = c_int_type(w)
        ctype_out, _ = c_int_type(out_bits)
        max_lit = c_full_max_lit(w)
        cket_mul = (
            "#include <quantum.h>\n#include <stdint.h>\nint main(void) {\n"
            f"    quant {ctype_in} a = superposition(0, {max_lit});\n"
            f"    quant {ctype_in} b = superposition(0, {max_lit});\n"
            f"    quant {ctype_out} p = ({ctype_out})((unsigned)a * (unsigned)b);\n"
            "    measure(p); measure(a); measure(b); return 0;\n}\n"
        )
        add_row(
            f"mul_{w}", "cket", "product", run_cket_metrics(cket_mul, opt="-O0", no_tables=True)
        )

        qiskit_mul_src = (
            f"mul = RGQFTMultiplier({w}, {out_bits})\n"
            f"qc = QuantumCircuit(mul.num_qubits)\n"
            f"qc.h(range({2 * w}))\n"
            f"qc.compose(mul, range(mul.num_qubits), inplace=True)"
        )

        def make_qk_mul(bits=w, obits=out_bits):
            def fn():
                mul = RGQFTMultiplier(bits, obits)
                qc = QuantumCircuit(mul.num_qubits)
                qc.h(range(2 * bits))
                qc.compose(mul, range(mul.num_qubits), inplace=True)
                return qc

            return fn

        add_row(
            f"mul_{w}", "qiskit", "rgqft", qiskit_transpile_metrics(make_qk_mul(), qiskit_mul_src)
        )

        qrisp_mul_src = (
            f"a = QuantumFloat({w}); b = QuantumFloat({w})\n"
            "for q in a: h(q)\n"
            "for q in b: h(q)\n"
            "p = a * b"
        )

        def make_qr_mul(bits=w):
            def fn():
                a = QuantumFloat(bits)
                b = QuantumFloat(bits)
                for q in a:
                    h(q)
                for q in b:
                    h(q)
                _ = a * b
                return a.qs

            return fn

        add_row(
            f"mul_{w}", "qrisp", "qfloat_mul", qrisp_transpile_metrics(make_qr_mul(), qrisp_mul_src)
        )

    # 4. Coherent phase oracle x*x == 9 (4-bit x + uncomputation)
    print("[Suite D] phase_oracle_sq9...", flush=True)
    cket_sq9 = (
        "#include <quantum.h>\n#include <stdint.h>\nint main(void) {\n"
        "    quant uint8_t x = superposition(0, 15);\n"
        "    if (x * x == 9)\n"
        "        phase(3.14159265358979323846);\n"
        "    measure(x); return 0;\n}\n"
    )
    add_row(
        "phase_oracle_sq9",
        "cket",
        "coherent_if",
        run_cket_metrics(cket_sq9, opt="-O0", no_tables=True),
    )

    qiskit_sq9_src = (
        "def build_sq9_oracle():\n"
        "    mul = RGQFTMultiplier(4, 8)\n"
        "    qc = QuantumCircuit(16)\n"
        "    for i in range(4): qc.cx(i, 4 + i)\n"
        "    qc.compose(mul, range(16), inplace=True)\n"
        "    for idx in [8, 9, 10, 11, 12, 13, 14, 15]:\n"
        "        if idx not in (8, 11): qc.x(idx)\n"
        "    qc.mcp(math.pi, [8, 9, 10, 11, 12, 13, 14], 15)\n"
        "    for idx in [8, 9, 10, 11, 12, 13, 14, 15]:\n"
        "        if idx not in (8, 11): qc.x(idx)\n"
        "    qc.compose(mul.inverse(), range(16), inplace=True)\n"
        "    for i in range(4): qc.cx(i, 4 + i)\n"
        "    return qc"
    )

    def build_qk_sq9_oracle(prepare_superposition: bool = True):
        mul = RGQFTMultiplier(4, 8)
        qc = QuantumCircuit(16)
        if prepare_superposition:
            qc.h(range(4))
        for i in range(4):
            qc.cx(i, 4 + i)
        qc.compose(mul, range(16), inplace=True)
        for idx in range(8, 16):
            if idx not in (8, 11):  # 9 = 0b00001001 -> bits 0 and 3 set
                qc.x(idx)
        qc.mcp(math.pi, [8, 9, 10, 11, 12, 13, 14], 15)
        for idx in range(8, 16):
            if idx not in (8, 11):
                qc.x(idx)
        qc.compose(mul.inverse(), range(16), inplace=True)
        for i in range(4):
            qc.cx(i, 4 + i)
        return qc

    add_row(
        "phase_oracle_sq9",
        "qiskit",
        "manual_uncomp",
        qiskit_transpile_metrics(lambda: build_qk_sq9_oracle(True), qiskit_sq9_src),
    )

    qrisp_sq9_src = (
        "@auto_uncompute\n"
        "def mark_sq9(qv, phase=math.pi):\n"
        "    c = (qv * qv == 9)\n"
        "    p(phase, c)\n"
        "x = QuantumFloat(4)\n"
        "for q in x: h(q)\n"
        "mark_sq9(x)"
    )

    @auto_uncompute
    def qr_mark_sq9(qv, phase=math.pi):
        c = qv * qv == 9
        p(phase, c)

    def build_qr_sq9():
        x = QuantumFloat(4)
        for q in x:
            h(q)
        qr_mark_sq9(x)
        return x.qs

    add_row(
        "phase_oracle_sq9",
        "qrisp",
        "auto_uncompute",
        qrisp_transpile_metrics(build_qr_sq9, qrisp_sq9_src),
    )

    # 5. Grover search N=16 (x*x == 9)
    print("[Suite D] grover_16...", flush=True)
    cket_grover = (ROOT / "examples" / "find.c").read_text(encoding="utf-8")
    add_row(
        "grover_16",
        "cket",
        "find_intrinsic",
        run_cket_metrics(cket_grover, opt="-O0", no_tables=True),
    )

    qiskit_grover_src = (
        "oracle = build_qk_sq9_oracle(prepare_superposition=False)\n"
        "grover = GroverOperator(oracle, reflection_qubits=[0, 1, 2, 3])\n"
        "qc = QuantumCircuit(16)\n"
        "qc.h(range(4))\n"
        "qc.compose(grover.power(3), inplace=True)"
    )

    def build_qk_grover():
        oracle = build_qk_sq9_oracle(prepare_superposition=False)
        grover = GroverOperator(oracle, reflection_qubits=[0, 1, 2, 3])
        qc = QuantumCircuit(16)
        qc.h(range(4))
        qc.compose(grover.power(3), inplace=True)
        return qc

    add_row(
        "grover_16",
        "qiskit",
        "grover_op_x3",
        qiskit_transpile_metrics(build_qk_grover, qiskit_grover_src),
    )

    qrisp_grover_src = (
        "@auto_uncompute\n"
        "def mark_sq9(qv, phase=math.pi):\n"
        "    c = (qv * qv == 9)\n"
        "    p(phase, c)\n"
        "qg = QuantumFloat(4)\n"
        "grovers_alg(qg, mark_sq9, winner_state_amount=1)"
    )

    def build_qr_grover():
        qg = QuantumFloat(4)
        grovers_alg(qg, qr_mark_sq9, winner_state_amount=1)
        return qg.qs

    add_row(
        "grover_16",
        "qrisp",
        "grovers_alg",
        qrisp_transpile_metrics(build_qr_grover, qrisp_grover_src),
    )

    # 6. 8-bit QPE
    print("[Suite D] qpe_8...", flush=True)
    cket_qpe = (ROOT / "examples" / "phase_estimation.c").read_text(encoding="utf-8")
    add_row("qpe_8", "cket", "fourier_loop", run_cket_metrics(cket_qpe, opt="-O0", no_tables=True))

    qiskit_qpe_src = (
        "u = QuantumCircuit(1)\n"
        "u.p(2 * math.pi * (3.0 / 256.0), 0)\n"
        "qc = QuantumCircuit(9)\n"
        "qc.x(8)\n"
        "qc.compose(phase_estimation(8, u), inplace=True)"
    )

    def build_qk_qpe():
        u = QuantumCircuit(1)
        u.p(2 * math.pi * (3.0 / 256.0), 0)
        qc = QuantumCircuit(9)
        qc.x(8)
        qc.compose(phase_estimation(8, u), inplace=True)
        return qc

    add_row(
        "qpe_8",
        "qiskit",
        "phase_estimation",
        qiskit_transpile_metrics(build_qk_qpe, qiskit_qpe_src),
    )

    qrisp_qpe_src = (
        "eig = QuantumBool(); eig.flip()\n"
        "def U(qv): p(2 * math.pi * (3.0 / 256.0), qv)\n"
        "res = QPE(eig, U, precision=8)"
    )

    def build_qr_qpe():
        eig = QuantumBool()
        eig.flip()

        def U(qv):
            p(2 * math.pi * (3.0 / 256.0), qv)

        res = QPE(eig, U, precision=8)
        return res.qs

    add_row("qpe_8", "qrisp", "qpe_builtin", qrisp_transpile_metrics(build_qr_qpe, qrisp_qpe_src))

    return rows


def main() -> None:
    EVIDENCE_DIR.mkdir(parents=True, exist_ok=True)
    gcc_ver = subprocess.run(
        [os.environ.get("CC", "gcc-11"), "--version"], capture_output=True, text=True
    ).stdout.splitlines()[0]
    git_sha = subprocess.run(
        ["git", "rev-parse", "--short", "HEAD"], cwd=ROOT, capture_output=True, text=True
    ).stdout.strip()
    cpu_model = ""
    try:
        for line in Path("/proc/cpuinfo").read_text().splitlines():
            if line.startswith("model name"):
                cpu_model = line.split(":", 1)[1].strip()
                break
    except OSError:
        cpu_model = platform.processor()

    meta = {
        "generated_at_utc": datetime.now(timezone.utc).isoformat(),
        "git_head": git_sha,
        "platform": platform.platform(),
        "cpu": cpu_model,
        "python": platform.python_version(),
        "gcc": gcc_ver,
        "qiskit_version": importlib.metadata.version("qiskit"),
        "qrisp_version": importlib.metadata.version("qrisp"),
        "decomposition_basis": BASIS_GATES,
        "cket_decomposition_model": "barenco_vchain_clean_ancilla_clifford_t",
    }

    suite_a = run_suite_a()
    suite_b_float, suite_b_sparse = run_suite_b()
    suite_c = run_suite_c()
    suite_d = run_suite_d()

    bundle = {
        "metadata": meta,
        "suite_a_integer_scaling": suite_a,
        "suite_b_ieee754": suite_b_float,
        "suite_b_sparse_wires": suite_b_sparse,
        "suite_c_opt_levels": suite_c,
        "suite_d_cross_framework": suite_d,
    }
    json_path = EVIDENCE_DIR / "v1_benchmarks.json"
    json_path.write_text(json.dumps(bundle, indent=2) + "\n", encoding="utf-8")

    # Flatten key rows to CSV for easy audit/inspection.
    csv_fields = [
        "suite",
        "benchmark",
        "framework",
        "variant",
        "op",
        "width",
        "name",
        "example",
        "opt",
        "target_logical_wires",
        "status",
        "sloc",
        "qubits",
        "logical_peak",
        "ancillary_peak",
        "decomposed_cnot",
        "decomposed_t",
        "decomposed_rz",
        "decomposed_toffolis",
        "decomposed_total_gates",
        "depth",
        "logical_depth",
        "synthesis_ms",
        "frontend_ir_ms",
        "backend_synthesis_ms",
        "compile_exe_ms",
        "sim_sparse_ms",
        "opt1_cnot",
        "opt1_depth",
        "error",
    ]
    all_rows = suite_a + suite_b_float + suite_b_sparse + suite_c + suite_d
    csv_path = EVIDENCE_DIR / "v1_benchmarks.csv"
    with csv_path.open("w", newline="", encoding="utf-8") as fh:
        writer = csv.DictWriter(fh, fieldnames=csv_fields, extrasaction="ignore")
        writer.writeheader()
        for row in all_rows:
            writer.writerow(row)
    print(f"Wrote {json_path} and {csv_path} ({len(all_rows)} rows).")


if __name__ == "__main__":
    main()
