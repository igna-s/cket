# Handoff técnico detallado: `|c>` (`CKet` v1.0.0-rc.3)

Este documento resume la arquitectura interna, lo que ya está implementado y verificado, los fundamentos teóricos (`Core-CKet`), la frontera con OpenQASM 3.0 y hardware físico, los benchmarks comparativos y lo que todavía falta en **`|c>` (`CKet`)** — respondiendo también las preguntas sobre alcance de alto nivel, `printf`, capas de abstracción e ingeniería de software.

---

## 1. Resumen ejecutivo: qué es `|c>` (`CKet`)

**`|c>` (`CKet` v1.0.0-rc.3)** es una extensión del lenguaje **ISO/IEC 9899:2011 (`C11`)** implementada como un **plugin nativo de GCC 11** (`src/cket_plugin.cpp`), acompañada por una IR cuántica tipada propia (`cket.qir` v1), un verificador independiente (`src/engine/verify.c`), un motor de síntesis reversible con descomputación automática (*uncomputation*) y un runtime híbrido en C (`src/cket_runtime.c`).

La decisión central de diseño fue **no inventar un lenguaje juguete ni reimplementar un parser aproximado de C**, sino engancharse adentro de GCC 11:
- El programador incluye `<quantum.h>` y declara variables con el calificador `quant` sobre tipos C11 estándar.
- GCC resuelve preprocesado, headers reales, promociones enteras (`uint8_t * uint8_t -> int`), layout de `struct`/`union`/bitfields y optimizaciones de control clásico.
- En el hook `PLUGIN_PRE_GENERICIZE` (sobre **GIMPLE**), el plugin extrae las regiones cuánticas, valida ownership lineal y no-clonación, baja la lógica a `cket.qir`, sintetiza compuertas reversibles y:
  - o bien **linkea un ejecutable ELF nativo standalone** (cero dependencia de Python, GCC o SDKs externos en runtime) con simulador denso (hasta **24 qubits**) o disperso opt-in (`CKET_SIMULATOR=sparse`, hasta **1024 wires físicos**),
  - o bien **exporta circuitos estáticos a OpenQASM 3.0** (`--emit-qasm`) y métricas descompuestas en **Clifford+T** (`cket_backend --metrics`).

---

## 2. Arquitectura interna (pipeline de 5 capas y mapa del código)

El compilador separa claramente el frontend C11, la semántica lineal, la IR tipada, la síntesis reversible y la ejecución/exportación:

```text
  Código C11 (#include <quantum.h>)
       │
       ▼
  [1] Driver CLI (src/cket.c) + GCC 11 Frontend Real
       │  gcc-11 -std=c11 -D__CKET__=1 -fplugin=cket_plugin.so
       │  Parseo C11, promociones, structs/bitfields -> GIMPLE
       ▼
  [2] Plugin GCC 11: Semántica, Ownership y Lowering (src/cket_plugin.cpp + *.inc)
       │  No-clonación, borrows, historial versionado, hoisting __cket_carg_*, stdlib
       ▼
  [3] Typed Quantum IR: cket.qir v1 JSON + Verificador (src/engine/verify.c)
       │  Tipos/anchos, dep_set, prueba div != 0, bounds de shifts/ramas (ar_bound)
       ▼
  [4] Motor de Síntesis Reversible + Uncomputation (build/libcket_quantum.a)
       │  Estructural table-free / ANF / IEEE-754 -> qc_gate (hasta 1024 wires)
       ├──────────────────────────────────────────┐
       ▼                                          ▼
  [5a] Exportación Estática & Métricas       [5b] Binario ELF Nativo (cket_runtime.c)
       --emit-qasm (OpenQASM 3.0 lógico)          Simulador denso (<= 24q, 256 MiB) o
       --metrics (Clifford+T Barenco)             disperso (CKET_SIMULATOR=sparse, <= 1024w)
```

### Mapa de subsistemas y archivos clave

| Capa | Archivos principales | Responsabilidad técnica |
| :--- | :--- | :--- |
| **1. Driver y Headers** | `src/cket.c`, `include/quantum.h`, `include/{string,stdlib,stdio,ctype,inttypes}.h` | Invoca `gcc-11` con `cket_plugin.so`, coordina compilación multi-TU (`.o` + sidecars `.cket_tu`), expone `quant` y primitivas vía `_Generic` e intercepta llamadas C11. |
| **2. Plugin Frontend GCC** | `src/cket_plugin.cpp`, `quantum_semantics.inc`, `quantum_frontend.inc`, `quantum_lifetimes.inc`, `quantum_phase.inc` | Hook `PLUGIN_PRE_GENERICIZE` (`finish_function`): captura funciones cuánticas, expande programas/loops, normaliza `SAVE_EXPR`, descubre declaraciones/usos, chequea ownership/borrows/historial y baja el AST a `__cket_apply*` + `cket.qir`. |
| **2b. Memoria y Stdlib en Frontend** | `quantum_heap.inc`, `quantum_memory.inc`, `quantum_coherent_index.inc`, `quantum_decimal.inc`, `quantum_string_*.inc`, `quantum_search_*.inc` | Baja `malloc`/`calloc`/`realloc`/`free`, `QuantumByteRange`, indexación coherente `arr[q]`, conversiones decimales, búsquedas/copias/concatenación de strings y hoisting `__cket_carg_*` para llamadas multi-argumento. |
| **3. IR Tipada y Verificador** | `src/engine/verify.c`, `phase_verify.inc`, `json.c` | Parsea y revalida `cket.qir` v1 JSON (**no** es LLVM QIR): IDs de registros, anchos/signos, aristas `dep_set`, `0 ∉ ⟦divisor⟧` (excluyendo `INT_MIN / -1`), `0 ≤ shift < w` y pruebas de intervalo por rama (`ar_bound`, tope 16 MiB). |
| **4. Motor de Síntesis y Memoria** | `src/engine/quantum.c`, `internal.h`, `arithmetic.inc`, `float_arithmetic.inc`, `structured.inc`, `inplace.inc`, `heap.inc`, `heap_memory.inc`, `swap_rebind.inc`, `runtime_versions.inc`, `circuit.inc`, `binding.inc` | Compila a `qc_gate` (`X`, `H`, `PHASE`, `MEASURE`, `RESET`) con máscaras multi-word de `1024` bits (`QC_MAX_PHYSICAL`). Incluye síntesis table-free de enteros (divisor 128-bit scratch, barrel shifters) y IEEE-754, polinomios ANF, fallback finito (`<= 12` bits), uncomputation, módulos `circuit()` y caché de planes (`plan_hits`). |
| **5. Runtime y Backend CLI** | `src/cket_runtime.c`, `heap_runtime.inc`, `simulator.c`, `sparse_simulator.inc`, `src/cket_backend.c` | Simulador denso (`<= 24q`) y disperso opt-in (`CKET_SIMULATOR=sparse`, `<= 1024` wires, `CKET_SPARSE_STATES` default `65536`). `cket_backend` ofrece `--validate`, `--emit-qasm`, `--resources`, `--metrics`, `--state`, `--specialize-ctype`, `--no-tables`, `--bindings`. |

### Estrategias de síntesis y control coherente en la Capa 4

1. **Tres rutas de síntesis en el motor:**
   - **Estructural table-free (`--no-tables`):** circuitos bit a bit para `+`, `-`, `*`, `/`, `%` (divisor con scratch de 128 bits), *barrel shifters*, ops in-place afines/permutaciones (`inplace.inc`) y pipeline IEEE-754 *unpack → align → round → pack* (`float_arithmetic.inc`).
   - **Simbólica polinomial sobre $\mathbb{F}_2$ (`structured.inc`):** polinomios en Forma Normal Algebraica (ANF / Reed-Muller) acotados a `256` términos por bit y `2,000,000` pasos de trabajo.
   - **Fallback finito exacto (`quantum.c`):** para expresiones pequeñas de hasta `12` bits relevantes de entrada, construye tabla de verdad + transformada ANF (desactivable con `--no-tables`).
2. **Cómo se compila un `if (e_q) { s1 } else { s2 }` coherente:**
   - Evalúa `e_q` sobre un bit ancilla limpio $W_p$ (`E-Compute`).
   - Emite `s1` controlado en $|1\rangle_{W_p}$ y `s2` controlado en $|0\rangle_{W_p}$.
   - Promueve fases globales (`phase(θ)`) a rotaciones de fase relativa controladas en $W_p$ (*phase kickback* coherente).
   - Verifica en cada `qc_emit` que $W_c \cap W_t = \emptyset$ (`!qc_mask_test(mask, target)`).
   - Descomputa $W_p$ a $|0\rangle$ al cerrar la rama.
3. **Uncomputation automático de Bennett:** todo temporal derivado (`auto_clean_zeros`) registra en `dep_set` de qué entradas depende; el verificador bloquea mutaciones o liberaciones de esas entradas hasta que ejecute el circuito inverso $U_t^\dagger$.

---

## 3. Qué se hizo hasta hoy (`v1.0.0-rc.3`): hitos y sentencias soportadas

El proyecto va mucho más allá de álgebra booleana; hoy cubre el perfil **C11 cotidiano (`A1`–`A12`)**:

### 3.1 Hitos completados en `v1.0.0-rc.3`

- **Expansión a 1024 wires y divisor de 128 bits (Wave 1A):** `QC_MAX_PHYSICAL` subió de `128` a `1024` mediante `qc_mask` multi-word, `QC_HEAP_MAX_ELEMENTS` a `1024`, y el scratch del divisor entero a `128` bits.
- **IEEE-754 `float`/`double` y `<math.h>` reversible (Waves 1B + 3):** aritmética completa `binary32`/`binary64` sin mediciones, puente `int ↔ float`, optimizador de potencias de 2, `++`/`--` en flotantes y primitivas reversibles (`fabs`, `copysign`, `signbit`, `fmin`, `fmax`, `fdim`, `trunc`, `floor`, `ceil`, `round`, `sqrt`, predicados `isless`/unordered).
- **Métricas Clifford+T descompuestas (`cket_backend --metrics`):** reemplaza conteos opacos de `MCX` por descomposición analítica Barenco V-chain a `{cx, h, x, s, sdg, t, tdg, rz}` y tiempos reales de síntesis.
- **Wave 2 de stdlib endurecida + call sequencing:** endurecimiento de `qsort`, `bsearch`, `strtok`, `snprintf` y `sscanf` (con acumuladores adaptativos `8 -> 16 -> 32` bits que bajaron la profundidad de `%u` de `32,066` a `4,259` — `88.9%` menos `MCX`), más *hoisting* izquierdo-a-derecho `__cket_carg_*` para que llamadas como `printf(..., measure(a[0]), measure(a[3]))` no rompan el historial por el orden derecha-a-izquierda de la ABI x86_64.

### 3.2 Qué se puede escribir en C11 hoy

- **Tipos y aritmética:** `quant bool`, enteros con/sin signo hasta `64` bits con promociones C11, `+ - * / %`, bitwise, barrel shifts, `div`/`ldiv`/`lldiv`/`imaxdiv`, `+=`/`-=`/`^=`, `float`/`double` IEEE-754 y `<math.h>` reversible.
- **Control de flujo:** `if`/`else` y `switch` coherentes (con rangos, `default`, `break`, `continue`, `return` en `void`), loops de CPU (`for`/`while`/`do-while`), loops acotados (`<= 4096` iteraciones), `goto` hacia adelante, funciones, punteros a función `quant`, recursión acotada, variádicas y vinculación multi-TU (`.cket_tu`).
- **Estructuras, memoria y `libc`:** `struct`, `union`, bitfields, indexación multi-eje coherente (`m[i][j]`), VLAs acotados, heap (`malloc`/`calloc`/`aligned_alloc`/`realloc`/`free` hasta 1024 elts) y **94 adaptadores parciales** sobre 1,224 APIs C11 inventariadas (`memcpy`, `memmove`, `memset`, `memcmp`, `strlen`, `strcmp`, `strncmp`, `strcpy`, `strncpy`, `strcat`, `strncat`, `memchr`, `strchr`, `strrchr`, `strpbrk`, `strstr`, `strspn`, `strcspn`, `atoi`/`strtol`, 14 funciones de `ctype.h`, más `qsort`, `bsearch`, `strtok`, `snprintf`, `sscanf`).
- **Primitivas cuánticas:** `superposition(lo, hi)`, `fourier`/`inverse_fourier`, `phase(theta)`/`phase_flip()`, `find`/`find_known` (Grover con conteo conocido), `search(x, pred, budget)` (conteo desconocido con cota de fallo `(7/8)^t`), `circuit`/`inverse_circuit`, `measure(x)` y `reset(x)`.

### 3.3 El caso puntual de `printf`

- **En el flujo host CPU:** `printf` funciona normalmente sobre valores clásicos o medidos (`printf("%u\n", measure(x))`), y además existen `snprintf`/`sscanf` reversibles sobre buffers `quant` acotados.
- **Dentro de un `if (cond_quant)` coherente:** `printf`, mutaciones de variables clásicas de host (`i++`), `measure()`, inline asm y loops no acotados están **prohibidos estáticamente**, porque la rama controlada cuánticamente debe compilar a una transformación estrictamente unitaria.

### Ejemplo concreto: de C11 a OpenQASM 3.0

`examples/entanglement.c`:

```c
#include <quantum.h>
#include <stdio.h>

int main(void) {
    quant bool a = 0;
    quant bool b = 0;
    fourier(a);
    if (a)
        b ^= 1;
    unsigned first = measure(a);
    unsigned second = measure(b);
    printf("%u %u\n", first, second);
    return first != second;
}
```

Salida de `build/cket examples/entanglement.c --emit-qasm`:

```qasm
OPENQASM 3.0;
include "stdgates.inc";
qubit[3] q;
bit[2] results;
h q[0];
ctrl(1) @ x q[0], q[2];
ctrl(1) @ x q[2], q[1];
ctrl(1) @ x q[0], q[2];
results[0] = measure q[0];
results[1] = measure q[1];
```

`q[0]` es `a`, `q[1]` es `b`, y `q[2]` es el bit de guarda del `if (a)` que se computa, controla `b ^= 1` y se descomputa automáticamente antes de medir.

---

## 4. OpenQASM 3.0, compuertas nativas, transpilación y hardware real

**Una aclaración clave de entrada:** CKet usa **OpenQASM 3.0 únicamente como un target de exportación estática opcional (`--emit-qasm`)**, **no** como representación interna ni como formato intermedio para ejecutar. Cuando compilás y corrés un programa normalmente (`cket prog.c --run`), nunca genera ni parsea OpenQASM: el pipeline interno hace `C11 -> GCC GIMPLE -> cket.qir v1 JSON -> structs qc_gate en memoria -> runtime nativo en C (simulador denso o disperso)`. De hecho, los programas híbridos con *feedback* dinámico en CPU (como `search()` o loops con control dinámico) rechazan explícitamente ser aplanados a QASM estático en `src/engine/quantum.c` porque perderían la interacción en vivo con el host.

Dicho eso, la frontera arquitectónica entre **circuito lógico** y **hardware físico** queda bien definida así:

1. **Qué emite `--emit-qasm` (`qc_qasm` en `src/engine/quantum.c`):**
   Emite **OpenQASM 3.0 lógico y agnóstico al hardware** (`OPENQASM 3.0; include "stdgates.inc";`), usando `x`, `h`, `p(θ)`, `gphase(θ)`, controles multi-qubit `ctrl(n) @ ...`, controles abiertos envueltos en pares `x q[b]; ... x q[b];`, `measure` y `reset`.
2. **Transpilación física y compuertas nativas de QPU:**
   Cada tecnología física tiene su propio set nativo y topología (superconductores IBM `{ecr, rz, sx, x}`, iones atrapados `{gpi, gpi2, ms}`, átomos neutros `{cz, r}`). CKet **no** hace *routing* topológico ni compilación física a un chip específico; ese paso le corresponde al transpilador del backend destino (Qiskit Transpiler, `tket`, `BQSKit` o el SDK del proveedor) tomando el OpenQASM 3.0 exportado.
3. **Métricas Clifford+T sin trampas (`cket_backend --metrics`):**
   `qc_metrics_json` descompone analíticamente el circuito lógico a `{cx, h, x, s, sdg, t, tdg, rz}` mediante **Barenco et al. (1995) V-chain con ancillas limpias**:
   - `Toffoli` $\to$ `6 CNOT + 7 T + 2 H + 1 S`
   - $C^n X$ ($n \ge 3$) $\to$ $2n - 3$ Toffolis (y reporta $n - 2$ ancillas limpias necesarias)
   - $C^n H$ ($n \ge 2$) $\to$ $2n - 2$ Toffolis + `1 CNOT + 2 T + 2 H + 2 S`
   - $C^n P(\theta)$ ($n \ge 3$) $\to$ $2(n - 2)$ Toffolis + `2 CNOT + 3 Rz`
   - Controles abiertos $\to$ `+2 X` por cada control en `0`.

---

## 5. Fundamentos teóricos (`Core-CKet`) y conexión con Ingeniería de Software

### 5.1 Cálculo formal `Core-CKet` (`docs/formal-core.md`)

- **Sistema de tipos con capacidades lineales/afines ($\Gamma; \Delta \vdash_q e_q : \tau_q$, $\Gamma; \Delta \vdash s \dashv \Delta'$):**
  Cada identificador en $\Delta$ tiene estado `Owned(w, dep_set, clean_mask) | BorrowedConst(owner) | BorrowedMut(owner) | Moved | Observed(c_val?) | HistoryRetained`.
- **Semántica operacional *big-step* ($\Downarrow$):**
  Sobre configuraciones $\langle \sigma, \rho, H \rangle$ (store clásico $\sigma$, operador densidad $\rho \in \mathcal{D}(\mathcal{H}_{\text{phys}})$ sobre $N \le 1024$ qubits, pila de inversos $H = [(id_k, U_k^\dagger)]$).
- **Teoremas centrales:**
  - **Teorema 1 (No-Clonación y Unitariedad Controlada Libre de Aliasing):** imposibilidad sintáctica de clonar $|\psi\rangle \mapsto |\psi\rangle \otimes |\psi\rangle$ (`T-Move`, `T-Borrow`, `T-Compute`) y garantía $W_c \cap W_t = \emptyset$ en cada compuerta emitida.
  - **Teorema 2 (Descomputación Limpia de Ancillas y Salida Sin Basura):** inspirado en **Bennett (1973)** y en el uncomputation seguro de **Silq (Bichsel et al., PLDI 2020)** adaptado a C imperativo mediante historial versionado.
- **Frontera formal explícita:** `Core-CKet` + `verify.c` prueban ownership, borrows, no-clonación y descomputación sobre la IR emitida; la invarianza a través de los pases de optimización de GCC (`-O0`..`-Os`) se apoya en el marcador interno `volatile` y validación diferencial empírica.

### 5.2 Conexión con Ingeniería de Software (*de requerimientos a circuito*)

En ingeniería de software clásica tenés la cadena *requerimientos/especificación → C → assembly*, con el compilador garantizando tipos y memoria. **CKet cubre el eslabón *especificación imperativa tipada en C11 → IR verificada → circuito lógico OpenQASM 3.0***: abstrae la gestión manual de ancillas, inversos $U^\dagger$ y no-clonación. Si el grupo de Josema y Laura Gatti en Montevideo trabaja en el tramo superior (de requerimientos/modelos a artefactos cuánticos), CKet puede funcionar directamente como **target compilable** de alto nivel en lugar de emitir OpenQASM crudo a mano.

---

## 6. Benchmarks (CKet vs Qiskit vs Qrisp) y verificación

Resultados medidos en `v1.0.0-rc.3` (`docs/paper/cket_v1_paper.md`, `117` benchmarks reproducibles en WSL2 Ubuntu 22.04, `i7-8750H`, contra **Qiskit 2.6.2** y **Qrisp 0.7.17** sobre `{cx, h, x, s, sdg, t, tdg, rz}`):

| Métrica / Caso | Resultado CKet (`--no-tables`) | Comparación / Detalle |
| :--- | :--- | :--- |
| **Latencia compilación + síntesis** | **21.9–32.8 ms** (`1.0–3.7 ms` backend) | Hasta **15.0x más rápido que Qiskit** (`493.0 ms`) y **26.7x más rápido que Qrisp** (`876.8 ms`) en `mul_8`. |
| **QPE 8 bits (`phase_estimation.c`)** | **184 CNOTs**, `192 Rz` (`52.1 ms`) | **3.2x menos CNOTs** que Qiskit (`590` CNOTs, `849 Rz`, `124.7 ms`). |
| **Aritmética 64 bits table-free** | `div`/`mod` en `450`/`513` qubits (`~4 s`) | `100%` libre de tablas dentro del techo de `1024` wires. |
| **IEEE-754 + `<math.h>`** | `everyday_math_geometry.c`: `934` qubits | Ni Qiskit 2.6.2 ni Qrisp 0.7.17 incluyen IEEE-754 built-in. |
| **Simulador disperso (`sparse`)** | `136` → `968` qubits en **3.57–23.15 ms** | Ejecución en C nativo sobre soporte ocupado acotado. |
| **Trade-off aritmética general** | `add_16`: `7,456` CNOT; `mul_8`: `70,288` CNOT | Más CNOTs que Cuccaro/QFT (`256` / `6,624` Qiskit), pero **exacto en Clifford+T (`Rz = 0`)**. Con síntesis exacta $\le 12$ bits, `grover_16` baja **116x** a `258` CNOT / `294` T en `9`q. |

**Batería de verificación en verde (`13/13` CI jobs):** `415` unit tests nativos (`cket_tests`), `3,667` checks en `76` ejemplos (`-O0`..`-Os`), `68,469` checks IEEE-754 (`validate_float`), `320` checks runtime + `40` rechazos estáticos + `36` inversiones completas de circuito (`validate-everyday-profile.py`), `89` checks dispersos (`validate_sparse`), **ASan + UBSan** limpios y validación cruzada independiente de OpenQASM 3 contra **QuEST 3.7.0** (amplitudes dentro de `1e-10` salvo fase global).

---

## 7. Qué falta y roadmap técnico

Si bien `v1.0.0-rc.3` cubre el perfil C11 cotidiano y la evaluación del paper, hay gaps explícitos abiertos para futuras iteraciones (documentados en `docs/v1-plan.md`, `docs/formal-core.md`, `README.md` y `docs/paper/cket_v1_paper.md`):

1. **Optimización del backend de síntesis aritmética:**
   Reemplazar o complementar la síntesis bit a bit genérica en `--no-tables` con sumadores tipo **Cuccaro**, multiplicadores especializados y pases de simplificación/cancelación de compuertas a nivel circuito para bajar el conteo de CNOT/T en enteros anchos y IEEE-754.
2. **Hardware real, LLVM QIR y transpilación física:**
   - Implementar emisión a **LLVM QIR** (`--emit-llvm`, hoy no implementado).
   - Conectar el OpenQASM 3.0 exportado con transpilación física (*routing*/layout y sets nativos de QPUs superconductores, iones atrapados o átomos neutros) y explorar ejecución híbrida con *feed-forward* real en hardware.
3. **Cobertura faltante de C11 y `<math.h>`:**
   - Funciones trascendentales de `<math.h>` (`sin`, `cos`, `exp`, `log`), además de `long double` y `_Complex`.
   - De las `1,224` interfaces C11 inventariadas (`docs/c11-library.json`), hay `94` adaptadores parciales, `368` metadatos y **`762` interfaces pendientes**.
   - Levantar restricciones parciales de Wave 2: comparadores arbitrarios en `qsort`, formatos/anchos generales en `snprintf`/`sscanf`, delimitadores superpuestos en `strtok` y manejo general de `NULL`/comparadores en `bsearch`.
4. **Control de flujo, lifetimes y ABI (`P3` y `P4` parciales):**
   - Loops cuánticos dinámicos no acotados (`while (q)`), `goto` arbitrario hacia atrás / reconstrucción completa de CFG y recursión no acotada.
   - Retornos tempranos generales de valores con ownership, identidades dependientes de rama, aliasing de punteros cuánticos fuera de vistas verificadas y ABI/linkeo externo general de `quant` entre TUs sin depender de sidecars `.cket_tu`.
5. **Frontera con GCC y reuso de planes (`P5` y `P7` parciales):**
   - Formalizar más allá del marcador interno `volatile` las garantías sobre los pases previos a `PLUGIN_PRE_GENERICIZE` y soportar versiones más recientes de GCC (hoy está atado a **GCC 11**).
   - Cachear plantillas parametrizadas y compuertas pre-sintetizadas entre invocaciones para evitar síntesis en primera llamada.
6. **Búsqueda adaptativa, modelos de ruido y campañas estadísticas (`P2` y `P6` parciales):**
   - Estrategias adaptativas de menor costo de queries que `search()` uniforme, simulación con modelos de ruido (hoy toda la simulación es ideal/unitaria) y campañas estadísticas más amplias de mediciones intermedias.
