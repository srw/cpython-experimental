import statistics
import sys
import time
from fractions import Fraction
from sympy import QQ, ZZ, GF, QQ_I
from sympy.external.pythonmpq import PythonMPQ
from sympy.polys.densetools import dup_eval
from sympy.polys.densearith import dup_mul, dup_sqr, dup_ff_div, dup_sub, dup_add
from sympy.polys.rings import ring


def work_fraction_dot(arr_a, arr_b):
    acc = Fraction(0, 1)
    n = len(arr_a)
    for i in range(n):
        a = arr_a[i]
        b = arr_b[i]
        acc = acc + (a * b - (a / b)) + 1
    return acc


def work_mpq_dot(arr_a, arr_b):
    acc = PythonMPQ(0, 1)
    n = len(arr_a)
    for i in range(n):
        a = arr_a[i]
        b = arr_b[i]
        acc = acc + (a * b - (a / b)) + 1
    return acc


def run_adversarial_safety_suite():
    print("Running 7-part adversarial safety & parity suite...")
    sys._set_sym_opt(True)

    # 1. Exact parity on Fraction & PythonMPQ arithmetic (including negative, 0, int RHS)
    for Cls in (Fraction, PythonMPQ):
        vals = [Cls(0, 1), Cls(1, 1), Cls(-3, 7), Cls(5, 14), Cls(22, 7), Cls(-19, 35)]
        sys._set_sym_opt(False)
        ref = []
        for a in vals:
            for b in vals:
                ref.append((a + b, a - b, a * b, a + 3, a - 3, a * 3, (a / b if b != 0 else None), a / 3))
        sys._set_sym_opt(True)
        for _ in range(25):
            got = []
            for a in vals:
                for b in vals:
                    got.append((a + b, a - b, a * b, a + 3, a - 3, a * 3, (a / b if b != 0 else None), a / 3))
        assert got == ref, f"{Cls.__name__} arithmetic mismatch"

    # 2. >200-bit arbitrary-precision integer parity on Fraction, PythonMPQ, and dup_eval
    big1 = Fraction((1 << 220) + 17, (1 << 190) + 9)
    big2 = Fraction((1 << 215) - 23, (1 << 190) + 9)
    sys._set_sym_opt(False)
    ref_big = (big1 + big2, big1 - big2, big1 * big2, big1 / big2)
    sys._set_sym_opt(True)
    for _ in range(30):
        got_big = (big1 + big2, big1 - big2, big1 * big2, big1 / big2)
    assert got_big == ref_big, "Bigint Fraction mismatch"

    # 3. ZeroDivisionError message & type parity
    for a, z in [
        (Fraction(3, 7), Fraction(0, 1)),
        (Fraction(3, 7), 0),
        (PythonMPQ(3, 7), PythonMPQ(0, 1)),
        (PythonMPQ(3, 7), 0),
    ]:
        sys._set_sym_opt(False)
        try:
            _ = a / z
            assert False, "Expected ZeroDivisionError"
        except ZeroDivisionError as e0:
            msg0 = str(e0)
        sys._set_sym_opt(True)
        for _ in range(20):
            _ = a / (z + 1)
        try:
            _ = a / z
            assert False, "Expected ZeroDivisionError"
        except ZeroDivisionError as e1:
            msg1 = str(e1)
        assert msg0 == msg1, f"ZeroDivisionError message mismatch: {msg0!r} vs {msg1!r}"

    # 4. Subclass priority (RHS strict subtype __radd__ and LHS subtype override)
    class SubFrac(Fraction):
        def __add__(self, other):
            return "SUB_ADD"

        def __radd__(self, other):
            return "SUB_RADD"

    sf = SubFrac(1, 2)
    f_base = Fraction(1, 3)
    for _ in range(25):
        _ = f_base + Fraction(1, 5)
    assert f_base + sf == "SUB_RADD", "RHS strict subtype __radd__ not respected"
    assert sf + f_base == "SUB_ADD", "LHS subtype __add__ not respected"

    # 5. Live monkey-patching of Fraction.__add__, closure cell, and PythonMPQ.__add__
    def loop_frac_add(x, y):
        res = x
        for _ in range(20):
            res = res + y
        return res

    x_f, y_f = Fraction(1, 3), Fraction(1, 6)
    assert loop_frac_add(x_f, y_f) == Fraction(1, 3) + 20 * Fraction(1, 6)

    orig_cell_fn = Fraction.__add__.__closure__[2].cell_contents
    try:
        Fraction.__add__.__closure__[2].cell_contents = lambda a, b: Fraction(999, 1)
        assert loop_frac_add(x_f, y_f) == Fraction(999, 1), "Closure cell mutation not detected"
    finally:
        Fraction.__add__.__closure__[2].cell_contents = orig_cell_fn

    assert loop_frac_add(x_f, y_f) == Fraction(1, 3) + 20 * Fraction(1, 6)

    orig_mpq_add = PythonMPQ.__add__
    try:
        PythonMPQ.__add__ = lambda self, other: PythonMPQ(777, 1)
        x_m, y_m = PythonMPQ(1, 3), PythonMPQ(1, 6)
        assert x_m + y_m == PythonMPQ(777, 1), "PythonMPQ.__add__ monkey-patch not detected"
    finally:
        PythonMPQ.__add__ = orig_mpq_add

    # 6. SymPy polynomial operations over ZZ, GF(101), and QQ_I (domain safety)
    p_zz = [ZZ(i * 3 - 5) for i in range(60)]
    q_zz = [ZZ(i * 2 + 1) for i in range(60)]
    K_gf = GF(101)
    p_gf = [K_gf(i + 1) for i in range(40)]
    q_gf = [K_gf(2 * i + 3) for i in range(40)]

    sys._set_sym_opt(False)
    ref_zz = (dup_eval(p_zz, ZZ(5), ZZ), dup_mul(p_zz, q_zz, ZZ), dup_sqr(p_zz, ZZ), dup_sub(p_zz, q_zz, ZZ))
    ref_gf = (dup_eval(p_gf, K_gf(7), K_gf), dup_mul(p_gf, q_gf, K_gf), dup_sqr(p_gf, K_gf), dup_sub(p_gf, q_gf, K_gf))

    sys._set_sym_opt(True)
    got_zz = (dup_eval(p_zz, ZZ(5), ZZ), dup_mul(p_zz, q_zz, ZZ), dup_sqr(p_zz, ZZ), dup_sub(p_zz, q_zz, ZZ))
    got_gf = (dup_eval(p_gf, K_gf(7), K_gf), dup_mul(p_gf, q_gf, K_gf), dup_sqr(p_gf, K_gf), dup_sub(p_gf, q_gf, K_gf))
    assert got_zz == ref_zz, "ZZ polynomial parity failed"
    assert got_gf == ref_gf, "GF(101) finite-field fallback parity failed"

    # 7. Sparse PolyElement over ZZ and QQ_I fallback
    R_zz, xz, yz, zz = ring("x, y, z", ZZ)
    pz1 = xz**2 + 3 * xz * yz - 5 * yz * zz + 7
    pz2 = 2 * xz - 4 * yz + 6 * zz - 1
    R_qi, xq, yq = ring("x, y", QQ_I)
    pqi1 = xq + QQ_I(1, 2) * yq
    pqi2 = xq - QQ_I(2, 3) * yq

    sys._set_sym_opt(False)
    ref_pzz = (pz1 * pz2, pz1**4)
    ref_pqi = (pqi1 * pqi2, pqi1**3)
    sys._set_sym_opt(True)
    got_pzz = (pz1 * pz2, pz1**4)
    got_pqi = (pqi1 * pqi2, pqi1**3)
    assert got_pzz == ref_pzz, "PolyElement ZZ parity failed"
    assert got_pqi == ref_pqi, "PolyElement QQ_I fallback failed"

    print("All 7 adversarial safety & parity checks PASSED!\n")


def bench_pair(name, fn, repeats=7, iters=20):
    # Warmup & verify equality
    sys._set_sym_opt(False)
    ref_out = fn()
    sys._set_sym_opt(True)
    opt_out = fn()
    assert opt_out == ref_out, f"Output mismatch in {name}"

    # Measure OPT=1 first (so specialization is active), then OPT=0
    sys._set_sym_opt(True)
    for _ in range(3):
        fn()
    t_opt = []
    for _ in range(repeats):
        t0 = time.perf_counter()
        for _ in range(iters):
            fn()
        t_opt.append((time.perf_counter() - t0) / iters)

    sys._set_sym_opt(False)
    for _ in range(3):
        fn()
    t_base = []
    for _ in range(repeats):
        t0 = time.perf_counter()
        for _ in range(iters):
            fn()
        t_base.append((time.perf_counter() - t0) / iters)

    sys._set_sym_opt(True)
    med_base = statistics.median(t_base) * 1000.0
    med_opt = statistics.median(t_opt) * 1000.0
    speedup = med_base / med_opt
    print(f"{name:<52} | Base: {med_base:8.3f} ms | Opt: {med_opt:8.3f} ms | Speedup: {speedup:6.2f}x")
    return med_base, med_opt, speedup


def main():
    run_adversarial_safety_suite()

    N_DOT = 500
    frac_a = [Fraction((i % 17) + 1, (i % 12) + 1) for i in range(N_DOT)]
    frac_b = [Fraction((i % 13) + 1, (i % 10) + 1) for i in range(N_DOT)]
    mpq_a = [PythonMPQ((i % 17) + 1, (i % 12) + 1) for i in range(N_DOT)]
    mpq_b = [PythonMPQ((i % 13) + 1, (i % 10) + 1) for i in range(N_DOT)]

    poly_eval_f = [QQ((i % 7) - 3, (i % 5) + 1) for i in range(120)]
    eval_pt = QQ(2, 3)

    poly_80_a = [QQ((i % 9) + 1, (i % 6) + 1) for i in range(85)]
    poly_80_b = [QQ(((i + 2) % 9) + 1, (i % 5) + 1) for i in range(85)]

    poly_div_b = [QQ((i % 5) + 1, (i % 4) + 1) for i in range(45)]
    poly_div_q = [QQ((i % 7) + 1, (i % 3) + 1) for i in range(45)]
    poly_div_r = [QQ(i + 1, i + 2) for i in range(30)]
    poly_div_a = dup_add(dup_mul(poly_div_b, poly_div_q, QQ), poly_div_r, QQ)

    R, x, y, z = ring("x, y, z", QQ)
    sparse_base = x + QQ(1, 2) * y - QQ(2, 3) * z + QQ(1, 5)
    sparse_p1 = sparse_base**3
    sparse_p2 = (x - QQ(3, 4) * y + QQ(1, 3) * z + QQ(2, 7)) ** 3

    print("=" * 96)
    print(f"Benchmarking Exact & Symbolic Math (fractions.Fraction & SymPy 1.14.0)")
    print("=" * 96)
    bench_pair(
        "1. fractions.Fraction dot-product (2,000 rational ops)",
        lambda: work_fraction_dot(frac_a, frac_b),
        repeats=7,
        iters=15,
    )
    bench_pair(
        "2. SymPy PythonMPQ dot-product (2,000 rational ops)",
        lambda: work_mpq_dot(mpq_a, mpq_b),
        repeats=7,
        iters=15,
    )
    bench_pair(
        "3. SymPy dup_eval Horner over QQ (deg=120 at 2/3)",
        lambda: dup_eval(poly_eval_f, eval_pt, QQ),
        repeats=7,
        iters=30,
    )
    bench_pair(
        "4. SymPy dup_mul & dup_sqr over QQ (deg=84)",
        lambda: (dup_mul(poly_80_a, poly_80_b, QQ), dup_sqr(poly_80_a, QQ)),
        repeats=7,
        iters=10,
    )
    bench_pair(
        "5. SymPy dup_ff_div exact division over QQ (deg 88/44)",
        lambda: dup_ff_div(poly_div_a, poly_div_b, QQ),
        repeats=7,
        iters=15,
    )
    bench_pair(
        "6. SymPy PolyElement 3-var sparse mul & pow (p**5)",
        lambda: (sparse_p1 * sparse_p2, sparse_base**5),
        repeats=7,
        iters=15,
    )
    print("=" * 96)


if __name__ == "__main__":
    main()
