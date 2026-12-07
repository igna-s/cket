#!/usr/bin/env python3
"""Generate v1.0 300-DPI figures and publication PDF directly from v1_benchmarks.json."""
from __future__ import annotations

import json
import sys
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.patches import FancyArrowPatch, FancyBboxPatch
import numpy as np
import pymupdf as fitz
from reportlab.lib import colors
from reportlab.lib.pagesizes import A4
from reportlab.lib.styles import ParagraphStyle, getSampleStyleSheet
from reportlab.lib.units import cm
from reportlab.platypus import (
    Image,
    KeepTogether,
    PageBreak,
    Paragraph,
    SimpleDocTemplate,
    Spacer,
    Table,
    TableStyle,
)

BASE = Path(__file__).resolve().parent
ROOT = BASE.parent.parent
EVIDENCE_JSON = BASE / "evidence" / "v1_benchmarks.json"
FIG_DIR = BASE / "figures" / "v1"
PDF_OUT = ROOT / "output" / "pdf" / "cket_v1_paper.pdf"

TEAL = "#0f5c6e"
GOLD = "#c77d19"
CORAL = "#b84435"
SLATE = "#475569"
INK = "#162129"
MIST = "#e6eef1"
LINE = "#cbd5e1"
PURPLE = "#5b4b8a"
GREEN = "#2d6a4f"


def setup_mpl() -> None:
    plt.rcParams.update(
        {
            "font.family": "DejaVu Sans",
            "font.size": 9.5,
            "axes.edgecolor": "#4b5a64",
            "axes.linewidth": 0.85,
            "axes.titlesize": 10.5,
            "axes.titleweight": "bold",
            "axes.labelsize": 9.2,
            "xtick.labelsize": 8.3,
            "ytick.labelsize": 8.3,
            "legend.fontsize": 8.2,
            "svg.fonttype": "none",
        }
    )


def save_fig(fig: plt.Figure, stem: str) -> None:
    FIG_DIR.mkdir(parents=True, exist_ok=True)
    fig.savefig(FIG_DIR / f"{stem}.png", dpi=300, bbox_inches="tight")
    fig.savefig(FIG_DIR / f"{stem}.svg", bbox_inches="tight")
    plt.close(fig)


def draw_box(ax, x, y, w, h, title, sub="", fc=MIST, ec=TEAL):
    patch = FancyBboxPatch(
        (x, y),
        w,
        h,
        boxstyle="round,pad=0.05,rounding_size=0.09",
        facecolor=fc,
        edgecolor=ec,
        linewidth=1.35,
    )
    ax.add_patch(patch)
    if sub:
        ax.text(
            x + w / 2,
            y + h * 0.64,
            title,
            ha="center",
            va="center",
            fontweight="bold",
            fontsize=8.8,
            color=INK,
        )
        ax.text(x + w / 2, y + h * 0.28, sub, ha="center", va="center", fontsize=7.6, color=SLATE)
    else:
        ax.text(
            x + w / 2,
            y + h / 2,
            title,
            ha="center",
            va="center",
            fontweight="bold",
            fontsize=8.8,
            color=INK,
        )


def draw_arrow(ax, p0, p1, label="", off=(0.0, 0.16)):
    arr = FancyArrowPatch(
        p0, p1, arrowstyle="-|>,head_width=0.22,head_length=0.35", lw=1.25, color=SLATE
    )
    ax.add_patch(arr)
    if label:
        mx = (p0[0] + p1[0]) / 2 + off[0]
        my = (p0[1] + p1[1]) / 2 + off[1]
        ax.text(mx, my, label, ha="center", va="center", fontsize=7.6, color=SLATE)


def build_fig1_architecture() -> None:
    fig, ax = plt.subplots(figsize=(9.5, 4.4))
    ax.set(xlim=(0, 10.2), ylim=(0, 5.1))
    ax.axis("off")

    draw_box(
        ax,
        0.15,
        3.85,
        2.05,
        0.9,
        "C11 + quant Source",
        "float/double, structs, libc",
        "#f1f5f9",
        TEAL,
    )
    draw_box(
        ax,
        2.95,
        3.85,
        2.8,
        0.9,
        "GCC 11 Plugin + Core-CKet",
        "Ownership, borrows, uncomputation",
        MIST,
        TEAL,
    )
    draw_box(
        ax,
        6.75,
        3.85,
        3.15,
        0.9,
        "cket.qir (v1 JSON IR)",
        "verify.c + ar_bound proofs",
        "#fef3c7",
        GOLD,
    )
    draw_arrow(ax, (2.25, 4.3), (2.90, 4.3))
    draw_arrow(ax, (5.80, 4.3), (6.70, 4.3), "GIMPLE lower")

    draw_box(
        ax,
        0.15,
        2.0,
        2.05,
        0.9,
        "Native ELF Host Binary",
        "CPU control, printf, I/O",
        "#f1f5f9",
        SLATE,
    )
    draw_box(
        ax, 2.95, 2.0, 2.8, 0.9, "cket_runtime.c Linker", "Hybrid call/measure runtime", MIST, TEAL
    )
    draw_box(
        ax,
        6.75,
        2.0,
        3.15,
        0.9,
        "Reversible Synthesis Engine",
        "Arithmetic, 128b div, IEEE-754",
        "#fef3c7",
        GOLD,
    )
    draw_arrow(ax, (3.25, 3.8), (1.85, 2.96), "Host C object", (-0.55, 0.08))
    draw_arrow(ax, (2.25, 2.45), (2.90, 2.45))
    draw_arrow(ax, (5.80, 2.45), (6.70, 2.45), "JSON dispatch")
    draw_arrow(ax, (8.32, 3.8), (8.32, 2.96), "Static verify", (0.72, 0.0))

    draw_box(
        ax,
        2.95,
        0.2,
        2.8,
        0.92,
        "Statevector Runtime",
        "Dense (<=24q) & Sparse (<=1024w)",
        "#ecfdf5",
        GREEN,
    )
    draw_box(
        ax,
        6.75,
        0.2,
        3.15,
        0.92,
        "OpenQASM 3 + --metrics",
        "Clifford+T / Barenco V-chain JSON",
        "#f3e8ff",
        PURPLE,
    )
    draw_arrow(ax, (7.45, 1.95), (4.85, 1.18), "Executable path", (-0.35, 0.15))
    draw_arrow(ax, (8.32, 1.95), (8.32, 1.18), "Static metrics", (0.72, 0.0))

    ax.text(
        5.1,
        4.92,
        "CKet v1.0 Hybrid Compilation, Formal Verification & Export Architecture",
        ha="center",
        fontweight="bold",
        fontsize=10.5,
        color=INK,
    )
    fig.tight_layout()
    save_fig(fig, "fig1_architecture")


def build_fig2_integer_scaling(bundle: dict) -> None:
    rows = bundle["suite_a_integer_scaling"]
    ops = ["add", "sub", "mul", "div", "mod", "lt", "shl"]
    widths = [4, 8, 12, 16, 32, 64]
    lookup = {(r["op"], r["width"]): r for r in rows if r.get("status") == "ok"}

    palette = {
        "add": TEAL,
        "sub": "#1e88a8",
        "mul": GOLD,
        "div": CORAL,
        "mod": "#8b2635",
        "lt": GREEN,
        "shl": PURPLE,
    }
    markers = {"add": "o", "sub": "s", "mul": "^", "div": "D", "mod": "v", "lt": "P", "shl": "X"}

    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(10.0, 4.0))
    for op in ops:
        ws = [w for w in widths if (op, w) in lookup]
        cnots = [lookup[(op, w)]["decomposed_cnot"] for w in ws]
        qubits = [lookup[(op, w)]["qubits"] for w in ws]
        ls = "--" if op in ("sub", "mod") else "-"
        ax1.plot(
            ws, cnots, marker=markers[op], linestyle=ls, color=palette[op], lw=1.7, ms=5.2, label=op
        )
        ax2.plot(
            ws,
            qubits,
            marker=markers[op],
            linestyle=ls,
            color=palette[op],
            lw=1.7,
            ms=5.2,
            label=op,
        )

    ax1.set_yscale("log")
    ax1.set_xticks(widths)
    ax1.set_xlabel("Register bit width (w)")
    ax1.set_ylabel("Decomposed CNOT gates (log scale)")
    ax1.set_title("Decomposed CNOT Scaling (--no-tables)")
    ax1.grid(True, which="both", alpha=0.22)
    ax1.legend(ncol=2, frameon=True, loc="upper left")

    ax2.axhline(1024, color=CORAL, ls=":", lw=1.3, label="1024-qubit limit")
    ax2.set_xticks(widths)
    ax2.set_ylim(0, 620)
    ax2.set_xlabel("Register bit width (w)")
    ax2.set_ylabel("Peak physical qubits")
    ax2.set_title("Physical Qubit Footprint vs Bit Width")
    ax2.grid(True, alpha=0.25)
    ax2.legend(ncol=2, frameon=True, loc="upper left")

    fig.tight_layout(w_pad=2.2)
    save_fig(fig, "fig2_integer_scaling")


def build_fig3_cross_framework_gates(bundle: dict) -> None:
    rows = bundle["suite_d_cross_framework"]
    benches = [
        ("bell", "Bell"),
        ("add_4", "Add-4"),
        ("add_8", "Add-8"),
        ("add_12", "Add-12"),
        ("add_16", "Add-16"),
        ("mul_4", "Mul-4"),
        ("mul_8", "Mul-8"),
        ("phase_oracle_sq9", "x^2==9"),
        ("grover_16", "Grover-16"),
        ("qpe_8", "QPE-8"),
    ]
    by_key = {(r["benchmark"], r["framework"]): r for r in rows}

    x = np.arange(len(benches))
    w = 0.26
    fws = [
        ("cket", "CKet (--no-tables)", TEAL),
        ("qiskit", "Qiskit 2.6.2 (opt0)", GOLD),
        ("qrisp", "Qrisp 0.7.17 (opt0)", PURPLE),
    ]

    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(10.6, 4.2))
    for idx, (fw, label, color) in enumerate(fws):
        offs = x + (idx - 1) * w
        cnots = [max(1, by_key[(b, fw)]["decomposed_cnot"]) for b, _ in benches]
        qubits = [by_key[(b, fw)]["qubits"] for b, _ in benches]
        ax1.bar(offs, cnots, width=w, color=color, label=label, edgecolor="white", linewidth=0.4)
        ax2.bar(offs, qubits, width=w, color=color, label=label, edgecolor="white", linewidth=0.4)

    ax1.set_yscale("log")
    ax1.set_ylim(top=3e5)
    ax1.set_xticks(x)
    ax1.set_xticklabels([lbl for _, lbl in benches], rotation=30, ha="right")
    ax1.set_ylabel("Decomposed CNOT gates (log scale)")
    ax1.set_title("Primitive CNOT Count Across Benchmarks")
    ax1.grid(True, axis="y", which="both", alpha=0.24)
    ax1.legend(loc="upper left", frameon=True)

    ax2.set_xticks(x)
    ax2.set_xticklabels([lbl for _, lbl in benches], rotation=30, ha="right")
    ax2.set_ylim(0, 72)
    ax2.set_ylabel("Compiled physical qubits")
    ax2.set_title("Physical Qubit Count Across Benchmarks")
    ax2.grid(True, axis="y", alpha=0.25)
    ax2.legend(loc="upper left", frameon=True)

    fig.tight_layout(w_pad=2.0)
    save_fig(fig, "fig3_cross_framework_gates")


def build_fig4_cross_framework_ergonomics(bundle: dict) -> None:
    rows = bundle["suite_d_cross_framework"]
    benches = [
        ("bell", "Bell"),
        ("add_4", "Add-4"),
        ("add_8", "Add-8"),
        ("add_12", "Add-12"),
        ("add_16", "Add-16"),
        ("mul_4", "Mul-4"),
        ("mul_8", "Mul-8"),
        ("phase_oracle_sq9", "x^2==9"),
        ("grover_16", "Grover-16"),
        ("qpe_8", "QPE-8"),
    ]
    by_key = {(r["benchmark"], r["framework"]): r for r in rows}

    x = np.arange(len(benches))
    w = 0.26
    fws = [
        ("cket", "CKet (GCC + Engine)", TEAL),
        ("qiskit", "Qiskit 2.6.2", GOLD),
        ("qrisp", "Qrisp 0.7.17", PURPLE),
    ]

    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(10.6, 4.2))
    for idx, (fw, label, color) in enumerate(fws):
        offs = x + (idx - 1) * w
        syn = [by_key[(b, fw)]["synthesis_ms"] for b, _ in benches]
        sloc = [by_key[(b, fw)]["sloc"] for b, _ in benches]
        ax1.bar(offs, syn, width=w, color=color, label=label, edgecolor="white", linewidth=0.4)
        ax2.bar(offs, sloc, width=w, color=color, label=label, edgecolor="white", linewidth=0.4)

    # Also plot CKet backend-only synthesis ms as scatter markers inside ax1
    backend_only = [by_key[(b, "cket")]["backend_synthesis_ms"] for b, _ in benches]
    ax1.plot(x - w, backend_only, "o", color="#082f38", ms=4.2, label="CKet backend only (ms)")

    ax1.set_yscale("log")
    ax1.set_ylim(top=2500)
    ax1.set_xticks(x)
    ax1.set_xticklabels([lbl for _, lbl in benches], rotation=30, ha="right")
    ax1.set_ylabel("Compilation + synthesis time (ms, log)")
    ax1.set_title("End-to-End Synthesis Latency (Median ms)")
    ax1.grid(True, axis="y", which="both", alpha=0.24)
    ax1.legend(loc="upper left", frameon=True, fontsize=7.6)

    ax2.set_xticks(x)
    ax2.set_xticklabels([lbl for _, lbl in benches], rotation=30, ha="right")
    ax2.set_ylabel("Kernel SLOC (complete runnable snippet)")
    ax2.set_title("Kernel Source Lines (Self-Contained C vs SDK)")
    ax2.grid(True, axis="y", alpha=0.25)
    ax2.legend(loc="upper left", frameon=True, fontsize=7.8)

    fig.tight_layout(w_pad=2.0)
    save_fig(fig, "fig4_cross_framework_ergonomics")


def build_fig5_ieee754_and_sparse(bundle: dict) -> None:
    f_rows = bundle["suite_b_ieee754"]
    s_rows = bundle["suite_b_sparse_wires"]

    fig, (ax1, ax2) = plt.subplots(
        1, 2, figsize=(10.6, 4.3), gridspec_kw={"width_ratios": [1.35, 1.0]}
    )

    def fmt_f_label(name: str) -> str:
        if name.startswith("example_"):
            return "ex: " + name[len("example_") :]
        if name.startswith("float_"):
            return "f32 " + name[len("float_") :]
        if name.startswith("double_"):
            return "f64 " + name[len("double_") :]
        return name

    labels = [fmt_f_label(r["name"]) for r in f_rows]
    qubits = [r["qubits"] for r in f_rows]
    sim_ms = [r["sim_sparse_ms"] for r in f_rows]
    y = np.arange(len(labels))
    bar_colors = [
        (
            CORAL
            if r["name"].startswith("example_")
            else (GOLD if r["name"].startswith("double_") else TEAL)
        )
        for r in f_rows
    ]
    ax1.barh(y, qubits, color=bar_colors, height=0.68)
    ax1.axvline(1024, color=CORAL, ls=":", lw=1.2)
    for idx, (q, sm) in enumerate(zip(qubits, sim_ms)):
        ax1.text(q + 15, idx, f"{q}q | {sm:.1f} ms", va="center", fontsize=7.5, color=INK)
    ax1.set_yticks(y)
    ax1.set_yticklabels(labels)
    ax1.invert_yaxis()
    ax1.set_xlim(0, 1220)
    ax1.set_xlabel("Physical qubits synthesized (--no-tables)")
    ax1.set_title("IEEE-754 float/double & <math.h> Kernels")
    ax1.grid(True, axis="x", alpha=0.24)

    sw = [r["qubits"] for r in s_rows]
    s_sim = [r["sim_sparse_ms"] for r in s_rows]
    s_syn = [r["synthesis_ms"] for r in s_rows]
    ax2.plot(sw, s_sim, "o-", color=GREEN, lw=2.0, ms=6, label="Sparse runtime (ms)")
    ax2.plot(sw, s_syn, "s--", color=TEAL, lw=1.8, ms=5.5, label="Compile+synth (ms)")
    for qv, rv in zip(sw, s_sim):
        ax2.annotate(
            f"{rv:.1f}ms",
            (qv, rv),
            xytext=(0, 8),
            textcoords="offset points",
            ha="center",
            fontsize=7.5,
            color=GREEN,
        )
    ax2.axvline(24, color=SLATE, ls=":", lw=1.1, label="Dense limit (24q)")
    ax2.set_xlabel("Active physical qubits (CKET_SIMULATOR=sparse)")
    ax2.set_ylabel("Latency (ms)")
    ax2.set_title("Sparse Simulator Latency up to 968 Qubits")
    ax2.set_ylim(-3, max(s_syn) * 1.18)
    ax2.grid(True, alpha=0.25)
    ax2.legend(loc="upper left", frameon=True, fontsize=7.8)

    fig.tight_layout(w_pad=2.0)
    save_fig(fig, "fig5_ieee754_and_sparse")


def build_fig6_opt_levels_and_verification(bundle: dict) -> None:
    c_rows = bundle["suite_c_opt_levels"]
    exs = [
        "entanglement",
        "find",
        "phase_estimation",
        "everyday_vector_chain",
        "float_double",
        "everyday_math_geometry",
    ]
    short = {
        "entanglement": "Bell",
        "find": "Grover",
        "phase_estimation": "QPE-8",
        "everyday_vector_chain": "VecChain",
        "float_double": "FloatDbl",
        "everyday_math_geometry": "MathGeom",
    }
    opts = ["-O0", "-O1", "-O2", "-O3", "-Os"]
    by_eo = {(r["example"], r["opt"]): r for r in c_rows}

    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(10.6, 4.1))

    opt_colors = {"-O0": TEAL, "-O1": GOLD, "-O2": PURPLE, "-O3": CORAL, "-Os": GREEN}
    x = np.arange(len(exs))
    bw = 0.15
    for idx, opt in enumerate(opts):
        vals = [by_eo[(ex, opt)]["sim_sparse_ms"] for ex in exs]
        ax1.bar(x + (idx - 2) * bw, vals, width=bw, color=opt_colors[opt], label=opt)

    ax1.set_yscale("log")
    ax1.set_ylim(top=2.5e4)
    ax1.set_xticks(x)
    ax1.set_xticklabels([short[ex] for ex in exs], rotation=22, ha="right")
    ax1.set_ylabel("Sparse execution time (ms, log)")
    ax1.set_title("Runtime Across GCC -O0..-Os (Invariant Qubits)")
    ax1.grid(True, axis="y", which="both", alpha=0.24)
    ax1.legend(ncol=3, frameon=True, loc="upper left", fontsize=7.6)

    # Right panel: verified checks summary across the repository suites (exact observed counts)
    suites = [
        ("validate_float (IEEE-754)", 68469),
        ("test_examples (76 x 5 opts)", 3667),
        ("cket_tests (native C unit)", 415),
        ("everyday-profile (O0+O2 prog)", 320),
        ("validate_sparse (1024w)", 89),
        ("everyday-profile (negatives)", 40),
        ("everyday-profile (inv proofs)", 36),
    ]
    s_labels = [s[0] for s in suites]
    s_vals = [s[1] for s in suites]
    y2 = np.arange(len(suites))
    ax2.barh(y2, s_vals, color=TEAL, height=0.64)
    ax2.set_xscale("log")
    for idx, v in enumerate(s_vals):
        ax2.text(v * 1.18, idx, f"{v:,}", va="center", fontsize=8.0, color=INK, fontweight="bold")
    ax2.set_yticks(y2)
    ax2.set_yticklabels(s_labels)
    ax2.invert_yaxis()
    ax2.set_xlim(10, 400000)
    ax2.set_xlabel("Verified checks passing (log scale)")
    ax2.set_title("Empirical Verification Coverage (Zero Failures)")
    ax2.grid(True, axis="x", which="both", alpha=0.24)

    fig.tight_layout(w_pad=2.0)
    save_fig(fig, "fig6_opt_levels_and_verification")


def make_table(data: list[list[str]], col_widths: list[float]) -> Table:
    tbl = Table(data, colWidths=col_widths, repeatRows=1)
    tbl.setStyle(
        TableStyle(
            [
                ("BACKGROUND", (0, 0), (-1, 0), colors.HexColor(TEAL)),
                ("TEXTCOLOR", (0, 0), (-1, 0), colors.white),
                ("FONTNAME", (0, 0), (-1, 0), "Helvetica-Bold"),
                ("FONTSIZE", (0, 0), (-1, -1), 7.8),
                ("LEADING", (0, 0), (-1, -1), 9.6),
                ("GRID", (0, 0), (-1, -1), 0.35, colors.HexColor(LINE)),
                ("ROWBACKGROUNDS", (0, 1), (-1, -1), [colors.white, colors.HexColor("#f7fafb")]),
                ("ALIGN", (1, 0), (-1, -1), "RIGHT"),
                ("ALIGN", (0, 0), (0, -1), "LEFT"),
                ("VALIGN", (0, 0), (-1, -1), "MIDDLE"),
                ("TOPPADDING", (0, 0), (-1, -1), 3.2),
                ("BOTTOMPADDING", (0, 0), (-1, -1), 3.2),
            ]
        )
    )
    return tbl


def build_pdf(bundle: dict) -> None:
    PDF_OUT.parent.mkdir(parents=True, exist_ok=True)
    styles = getSampleStyleSheet()
    title_st = ParagraphStyle(
        "V1Title",
        parent=styles["Title"],
        fontName="Helvetica-Bold",
        fontSize=17.5,
        leading=21.5,
        textColor=colors.HexColor(INK),
        spaceAfter=6,
    )
    sub_st = ParagraphStyle(
        "V1Sub",
        parent=styles["Normal"],
        fontSize=9.5,
        leading=13,
        textColor=colors.HexColor(SLATE),
        spaceAfter=10,
    )
    h1_st = ParagraphStyle(
        "V1H1",
        parent=styles["Heading1"],
        fontName="Helvetica-Bold",
        fontSize=12.5,
        leading=15.5,
        textColor=colors.HexColor(TEAL),
        spaceBefore=10,
        spaceAfter=4,
    )
    h2_st = ParagraphStyle(
        "V1H2",
        parent=styles["Heading2"],
        fontName="Helvetica-Bold",
        fontSize=10.5,
        leading=13.5,
        textColor=colors.HexColor(INK),
        spaceBefore=7,
        spaceAfter=3,
    )
    body_st = ParagraphStyle(
        "V1Body",
        parent=styles["Normal"],
        fontSize=9.3,
        leading=13.4,
        textColor=colors.HexColor(INK),
        spaceAfter=5,
    )
    cap_st = ParagraphStyle(
        "V1Cap",
        parent=styles["Italic"],
        fontSize=8.3,
        leading=11.0,
        textColor=colors.HexColor(SLATE),
        spaceBefore=2,
        spaceAfter=8,
    )

    meta = bundle["metadata"]
    suite_d = {(r["benchmark"], r["framework"]): r for r in bundle["suite_d_cross_framework"]}
    suite_a = {(r["op"], r["width"]): r for r in bundle["suite_a_integer_scaling"]}
    suite_b = {r["name"]: r for r in bundle["suite_b_ieee754"]}
    suite_sp = bundle["suite_b_sparse_wires"]

    doc = SimpleDocTemplate(
        str(PDF_OUT),
        pagesize=A4,
        leftMargin=1.65 * cm,
        rightMargin=1.65 * cm,
        topMargin=1.65 * cm,
        bottomMargin=1.65 * cm,
        title="|c> (CKet) v1.0 Technical Paper",
        author="Ignacio Schwindt",
    )

    story = []
    story.append(
        Paragraph(
            "|c> (CKet): Compiling High-Level Hybrid Quantum-Classical C11 via GCC 11 Plugin Synthesis and Ownership Typing",
            title_st,
        )
    )
    story.append(
        Paragraph(
            f"<b>Ignacio Schwindt</b> (igna-s) &nbsp;&middot;&nbsp; v1.0.0-rc.3 Evaluation Release &nbsp;&middot;&nbsp; "
            f"GCC {meta['gcc'].split()[1]} / Qiskit {meta['qiskit_version']} / Qrisp {meta['qrisp_version']} / {meta['cpu']}",
            sub_st,
        )
    )

    story.append(
        Paragraph(
            "<b>Abstract.</b> High-level quantum programming frameworks predominantly embed domain-specific circuit builders "
            "inside Python (e.g., Qiskit, Qrisp) or introduce standalone functional languages (e.g., Silq, Quipper). "
            "Consequently, systems programmers cannot write quantum dataflow directly inside standard ISO C11 with native "
            "compiler integer promotions, pointers, structs, IEEE-754 floating-point arithmetic, and C standard library utilities "
            "without sacrificing type safety or clean ancilla uncomputation. We present <b>|c&gt; (CKet)</b>, an open-source GCC 11 "
            "compiler plugin, typed IR verifier (<i>cket.qir</i>), reversible synthesis engine, and hybrid runtime that integrates "
            "a statically checked <code>quant</code> type qualifier into real GCC C11. In addition to Core-CKet ownership typing "
            "and automatic Bennett uncomputation across 64-bit integer and IEEE-754 <code>float</code>/<code>double</code> "
            "subprograms, CKet v1.0 introduces exact decomposed Clifford+T resource accounting (<code>cket_backend --metrics</code>), "
            "a 1024-wire sparse statevector engine, and hardened Wave 2 C library adapters. Across 117 reproducible benchmarks, CKet "
            "synthesizes complex arithmetic kernels in 21.9–57.5 ms (up to 26.7x faster synthesis than Qrisp and 15.0x faster than Qiskit), "
            "achieves 3.2x fewer CNOTs than Qiskit on 8-bit QPE (184 vs 590), scales table-free to 64-bit division and 968-qubit "
            "sparse simulation (23.2 ms), and exposes concrete C-semantics vs QFT gate-count tradeoffs for future backend passes.",
            body_st,
        )
    )

    story.append(Paragraph("1. Introduction & Architecture", h1_st))
    story.append(
        Paragraph(
            "Circuit construction SDKs delegate reversible arithmetic, ancilla lifetimes, and type promotions to runtime Python metaprogramming, "
            "severing the link to systems-level tooling and C ABI structures. Conversely, CKet hooks directly inside GCC 11 post-frontend GIMPLE "
            "(Figure 1) to honor exact ISO/IEC 9899:2011 integer promotions, struct/union bitfields, pointers, VLAs, and IEEE-754 representations, "
            "while isolating quantum values from classical CPU storage under Core-CKet single-ownership discipline (formalized in "
            "<code>docs/formal-core.md</code>).",
            body_st,
        )
    )
    story.append(
        KeepTogether(
            [
                Image(str(FIG_DIR / "fig1_architecture.png"), width=16.8 * cm, height=7.78 * cm),
                Paragraph(
                    "Figure 1: End-to-end compilation pipeline connecting GCC 11 GIMPLE lowering, typed IR verification, reversible synthesis, Clifford+T --metrics accounting, OpenQASM 3 export, and dense/sparse C simulation.",
                    cap_st,
                ),
            ]
        )
    )

    story.append(Paragraph("2. Core-CKet Typing & Wave 2 Stdlib Hardening", h1_st))
    story.append(
        Paragraph(
            "Core-CKet assigns each live quantum register a linear capability state (<i>Owned</i>, <i>BorrowedConst</i>, <i>BorrowedMut</i>, "
            "<i>Moved</i>, or <i>Observed</i>) with reversible dependency tracking. Theorem 1 proves no-cloning and control-target wire disjointness "
            "for coherent branches; Theorem 2 proves clean ancilla restoration to |0&gt; for well-typed terminating programs. Empirically, Wave 2 stdlib "
            "adapters now enforce strict left-to-right call-argument sequencing for multiple inline <code>measure()</code> arguments, reject non-direct "
            "<code>qsort</code>/<code>bsearch</code> comparators, track superposed pointer nulls cleanly, reject superposed delimiters in <code>strtok</code>, "
            "and lower multi-digit unsigned/signed <code>snprintf</code>/<code>sscanf</code> via step-adaptive accumulators (8 to 32 bits) with zero "
            "truth-table fallbacks under <code>--no-tables</code>.",
            body_st,
        )
    )

    story.append(Paragraph("3. Reversible Synthesis & Decomposed Clifford+T Metrics", h1_st))
    story.append(
        Paragraph(
            "Previous CKet reports counted unexpanded multi-controlled X gates (MCX) without hardware decomposition, masking real Toffoli/CNOT costs. "
            "CKet v1.0 adds <code>qc_metrics_json</code> (<code>cket_backend --metrics</code>), decomposing open controls, Toffoli (6 CNOT, 7 T, 2 H, 1 S), "
            "n-control MCX (2n-3 Toffolis with clean V-chain ancillas), and controlled phases to primitive <code>{cx, h, x, s, t, rz}</code> counts. "
            "Figure 2 plots complete table-free scaling across widths w = 4..64 for all seven integer operators, including 64-bit multiplication "
            f"({suite_a[('mul', 64)]['decomposed_cnot']:,} CNOT, {suite_a[('mul', 64)]['synthesis_ms']:.1f} ms) and 64-bit division "
            f"({suite_a[('div', 64)]['qubits']} qubits, {suite_a[('div', 64)]['decomposed_cnot']:,} CNOT, {suite_a[('div', 64)]['synthesis_ms']:.1f} ms).",
            body_st,
        )
    )
    story.append(
        KeepTogether(
            [
                Image(str(FIG_DIR / "fig2_integer_scaling.png"), width=17.2 * cm, height=6.88 * cm),
                Paragraph(
                    "Figure 2: Table-free (--no-tables) decomposed CNOT counts and peak physical qubit usage across 4- to 64-bit integer operations.",
                    cap_st,
                ),
            ]
        )
    )

    story.append(
        Paragraph("4. Cross-Framework Comparison: CKet vs Qiskit 2.6.2 & Qrisp 0.7.17", h1_st)
    )
    story.append(
        Paragraph(
            "Table 1 and Figures 3–4 evaluate ten shared benchmarks transpiled into identical primitive basis gates <code>{cx, h, x, s, sdg, t, tdg, rz}</code> "
            "(<code>optimization_level=0</code> baseline in Qiskit/Qrisp plus <code>opt1</code> check). Results reveal a crisp architectural contrast: "
            "CKet compiles C kernels an order of magnitude faster than Python circuit construction/transpilation (21.9–52.1 ms end-to-end vs 64.6–876.8 ms for arithmetic/Grover) "
            "and uses 3.2x fewer CNOTs than Qiskit on 8-bit QPE (184 vs 590), while preserving C wrapping bitvector semantics in Clifford+T without floating-point QFT rotations. "
            "Conversely, on 16-bit addition and 8-bit multiplication without truth tables, Qiskit's specialized Cuccaro/QFT library generators produce significantly shallower "
            "gate counts than CKet's general clean-ancilla V-chain multiplier. Note also that default table-enabled CKet (when oracle inputs <= 12 bits) reduces <code>find.c</code> "
            "Grover CNOTs 116x from 30,156 down to 258 CNOT / 294 T on 9 qubits.",
            body_st,
        )
    )

    tbl_data = [
        [
            "Benchmark",
            "CKet Q / CNOT / T (ms)",
            "Qiskit Q / CNOT / Rz (ms)",
            "Qrisp Q / CNOT / Rz (ms)",
        ]
    ]
    bench_order = [
        ("bell", "Bell"),
        ("add_4", "Add-4"),
        ("add_8", "Add-8"),
        ("add_12", "Add-12"),
        ("add_16", "Add-16"),
        ("mul_4", "Mul-4"),
        ("mul_8", "Mul-8"),
        ("phase_oracle_sq9", "Oracle x^2==9"),
        ("grover_16", "Grover N=16"),
        ("qpe_8", "QPE-8"),
    ]
    for bkey, blbl in bench_order:
        ck = suite_d[(bkey, "cket")]
        qk = suite_d[(bkey, "qiskit")]
        qr = suite_d[(bkey, "qrisp")]
        qk_rt = qk["decomposed_t"] if bkey.startswith("add_") else qk["decomposed_rz"]
        qk_tag = "T" if bkey.startswith("add_") else "Rz"
        qr_rt = (
            qr["decomposed_t"] if bkey in ("phase_oracle_sq9", "grover_16") else qr["decomposed_rz"]
        )
        qr_tag = "T+Rz" if bkey in ("phase_oracle_sq9", "grover_16") else "Rz"
        qr_val = (
            f"{qr['decomposed_t']}+{qr['decomposed_rz']}"
            if bkey in ("phase_oracle_sq9", "grover_16")
            else f"{qr_rt:,}"
        )
        tbl_data.append(
            [
                blbl,
                f"{ck['qubits']} / {ck['decomposed_cnot']:,} / {ck['decomposed_t']:,} ({ck['synthesis_ms']:.1f})",
                f"{qk['qubits']} / {qk['decomposed_cnot']:,} / {qk_rt:,}{qk_tag} ({qk['synthesis_ms']:.1f})",
                f"{qr['qubits']} / {qr['decomposed_cnot']:,} / {qr_val}{qr_tag} ({qr['synthesis_ms']:.1f})",
            ]
        )
    story.append(make_table(tbl_data, [2.7 * cm, 4.9 * cm, 5.0 * cm, 5.0 * cm]))
    story.append(
        Paragraph(
            "Table 1: Cross-framework decomposed gate counts, physical qubits, and synthesis latency (median of 3 runs) over {cx, h, x, s, sdg, t, tdg, rz}.",
            cap_st,
        )
    )

    story.append(
        KeepTogether(
            [
                Image(
                    str(FIG_DIR / "fig3_cross_framework_gates.png"),
                    width=17.4 * cm,
                    height=6.89 * cm,
                ),
                Paragraph(
                    "Figure 3: Primitive CNOT counts (log scale) and physical qubit requirements across CKet, Qiskit 2.6.2, and Qrisp 0.7.17.",
                    cap_st,
                ),
            ]
        )
    )
    story.append(
        KeepTogether(
            [
                Image(
                    str(FIG_DIR / "fig4_cross_framework_ergonomics.png"),
                    width=17.4 * cm,
                    height=6.89 * cm,
                ),
                Paragraph(
                    "Figure 4: End-to-end compile+synthesis latency (ms, with CKet backend-only dots) and standalone kernel SLOC.",
                    cap_st,
                ),
            ]
        )
    )

    story.append(
        Paragraph("5. IEEE-754 Floating-Point, Sparse 1024-Wire Simulation & Verification", h1_st)
    )
    story.append(
        Paragraph(
            f"Unlike Qiskit and Qrisp, CKet compiles native C11 <code>float</code> and <code>double</code> expressions plus <code>&lt;math.h&gt;</code> calls directly "
            f"(Figure 5, left): standalone IEEE-754 operations span {suite_b['float_div']['qubits']}–{suite_b['double_add']['qubits']} qubits and simulate natively in "
            f"{suite_b['float_div']['sim_sparse_ms']:.1f}–{suite_b['double_add']['sim_sparse_ms']:.1f} ms under <code>CKET_SIMULATOR=sparse</code>, while "
            f"<code>examples/everyday_math_geometry.c</code> (<code>hypot_f = sqrtf(fx*fx + fy*fy)</code>, <code>fdim/fmax/fmin</code>, <code>floorf/ceilf/truncf/roundf</code>) "
            f"synthesizes {suite_b['example_everyday_math_geometry']['qubits']} qubits and runs end-to-end in {suite_b['example_everyday_math_geometry']['sim_sparse_ms']/1000:.2f} s. "
            f"Sparse execution on structured 64-bit word arrays scales smoothly from {suite_sp[0]['qubits']} qubits ({suite_sp[0]['sim_sparse_ms']:.2f} ms) up to "
            f"{suite_sp[-1]['qubits']} physical qubits in {suite_sp[-1]['sim_sparse_ms']:.2f} ms (Figure 5, right). Across GCC levels <code>-O0..-Os</code> (Figure 6, left), "
            "qubit footprints remain 100% invariant while Figure 6 (right) summarizes the repository verification suite (zero failures under normal, ASan/UBSan, and QuEST 3.7.0 QASM checks).",
            body_st,
        )
    )
    story.append(
        KeepTogether(
            [
                Image(
                    str(FIG_DIR / "fig5_ieee754_and_sparse.png"), width=17.4 * cm, height=7.06 * cm
                ),
                Paragraph(
                    "Figure 5: Native IEEE-754 binary32/binary64 resource footprints with sparse runtimes (left) and sparse simulator scaling up to 968 qubits (right).",
                    cap_st,
                ),
            ]
        )
    )
    story.append(
        KeepTogether(
            [
                Image(
                    str(FIG_DIR / "fig6_opt_levels_and_verification.png"),
                    width=17.4 * cm,
                    height=6.73 * cm,
                ),
                Paragraph(
                    "Figure 6: GCC -O0..-Os sparse runtime invariance (left) and empirical verification suite coverage across all test harnesses (right).",
                    cap_st,
                ),
            ]
        )
    )

    story.append(Paragraph("6. Conclusions & Threats to Validity", h1_st))
    story.append(
        Paragraph(
            "CKet v1.0 demonstrates that embedding quantum ownership, reversible uncomputation, and IEEE-754 + everyday C synthesis directly inside an industrial "
            "C11 compiler (GCC 11) achieves fast native compilation and unique systems language fidelity, without claiming full GCC pass mechanization or drop-in parity "
            "with every C11 host library. Integrating Cuccaro ripple-carry adders and modular QFT multipliers into CKet's backend represents the clearest path to matching "
            "Qiskit/Qrisp gate counts alongside CKet's C-semantics synthesis speed.",
            body_st,
        )
    )

    doc.build(story)


def verify_pdf() -> None:
    doc = fitz.open(PDF_OUT)
    pages = len(doc)
    text_len = sum(len(page.get_text("text")) for page in doc)
    print(f"PDF generated: {PDF_OUT} ({pages} pages, {text_len} extracted chars)")
    if pages < 4 or text_len < 3000:
        raise RuntimeError(f"Unexpected PDF size: pages={pages}, text_len={text_len}")


def main() -> int:
    setup_mpl()
    bundle = json.loads(EVIDENCE_JSON.read_text(encoding="utf-8"))
    build_fig1_architecture()
    build_fig2_integer_scaling(bundle)
    build_fig3_cross_framework_gates(bundle)
    build_fig4_cross_framework_ergonomics(bundle)
    build_fig5_ieee754_and_sparse(bundle)
    build_fig6_opt_levels_and_verification(bundle)
    build_pdf(bundle)
    verify_pdf()
    return 0


if __name__ == "__main__":
    sys.exit(main())
