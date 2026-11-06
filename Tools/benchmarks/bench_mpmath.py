"""
Benchmark and Adversarial Verification Suite for Ecosystem #3:
Arbitrary-Precision Floating-Point & Special Functions (mpmath 1.3.0)
"""

import os
import sys
import time
import statistics

# Ensure mpmath 1.3.0 is importable
SITE_PACKAGES = "/Users/srw/.pyenv/versions/3.12.11/lib/python3.12/site-packages"
if SITE_PACKAGES not in sys.path and os.path.isdir(SITE_PACKAGES):
    sys.path.insert(0, SITE_PACKAGES)

import mpmath
from mpmath import mp, mpf, matrix
from mpmath.ctx_mp_python import _mpf
from mpmath.libmp.libmpf import (
    _normalize, _normalize1, from_man_exp, from_int, from_float,
    mpf_add, mpf_sub, python_mpf_mul, python_mpf_mul_int,
    mpf_div, mpf_rdiv_int, mpf_pos, mpf_neg, mpf_abs, mpf_sign,
    mpf_cmp, mpf_eq, mpf_lt, mpf_le, mpf_gt, mpf_ge,
    fzero, fone, finf, fninf, fnan,
)
from mpmath.libmp.libintmath import python_bitcount, isqrt_small_python, isqrt_fast_python
from mpmath.libmp.libelefun import exp_basecase, exp_fixed, cos_sin_basecase, mpf_exp


def run_adversarial_tests():
    print("Running adversarial correctness & safety tests...")

    # 1. Low-level bitcount & isqrt across small, medium, and huge integers
    test_ints = [0, 1, 2, 3, 7, 8, 255, 256, (1 << 53) - 1, 1 << 53,
                 (1 << 64) - 1, 1 << 64, (1 << 100) + 12345,
                 (1 << 127) - 1, (1 << 300) + 999999]
    for n in test_ints:
        sys._set_mpmath_opt(False)
        bc_ref = python_bitcount(n)
        isq_s_ref = isqrt_small_python(n)
        isq_f_ref = isqrt_fast_python(n)
        sys._set_mpmath_opt(True)
        for _ in range(10):
            assert python_bitcount(n) == bc_ref, f"bitcount mismatch for {n}"
            assert isqrt_small_python(n) == isq_s_ref, f"isqrt_small mismatch for {n}"
            assert isqrt_fast_python(n) == isq_f_ref, f"isqrt_fast mismatch for {n}"

    # 2. All 5 rounding modes ('n', 'f', 'c', 'd', 'u') across _normalize, _normalize1,
    #    from_man_exp, and mpf arithmetic
    rounding_modes = ['n', 'f', 'c', 'd', 'u']
    test_mantissas = [
        0, 1, 3, 7, 15, 31, 63, 255, 256, 1024,
        (1 << 53) - 1, (1 << 53) + 1, (1 << 54) - 1, (1 << 54) - 3,
        (1 << 80) + (1 << 27), (1 << 80) + (1 << 27) + 1,
        (1 << 80) + (1 << 26), (1 << 80) + (1 << 26) + 1,
        (1 << 120) - 1, (1 << 200) + (1 << 147) + 5,
    ]
    for rnd in rounding_modes:
        for sign in (0, 1):
            for man in test_mantissas:
                bc = python_bitcount(man)
                for prec in (1, 5, 20, 53, 113):
                    sys._set_mpmath_opt(False)
                    ref_norm = _normalize(sign, man, -10, bc, prec, rnd)
                    ref_fme = from_man_exp(-man if sign else man, -10, prec, rnd)
                    if man & 1 or man == 0:
                        ref_norm1 = _normalize1(sign, man, -10, bc, prec, rnd)
                    sys._set_mpmath_opt(True)
                    for _ in range(5):
                        got_norm = _normalize(sign, man, -10, bc, prec, rnd)
                        got_fme = from_man_exp(-man if sign else man, -10, prec, rnd)
                        assert got_norm == ref_norm, f"_normalize mismatch: {sign}, {man}, {prec}, {rnd}: {got_norm} != {ref_norm}"
                        assert got_fme == ref_fme, f"from_man_exp mismatch: {got_fme} != {ref_fme}"
                        if man & 1 or man == 0:
                            got_norm1 = _normalize1(sign, man, -10, bc, prec, rnd)
                            assert got_norm1 == ref_norm1, f"_normalize1 mismatch: {got_norm1} != {ref_norm1}"

    # 3. High-level mpf arithmetic across all 5 rounding modes and dynamic precisions
    for dps in (15, 50, 200):
        for rnd in rounding_modes:
            with mp.workdps(dps):
                mp.rounding = rnd
                vals_str = ["1.234567890123456789", "-3.141592653589793238",
                            "0.0000000000012345", "9876543210.123456789", "0", "-0.5"]
                sys._set_mpmath_opt(False)
                xs_ref = [mpf(s) for s in vals_str]
                ref_results = []
                for a in xs_ref:
                    ref_results.append((-a)._mpf_)
                    ref_results.append(abs(a)._mpf_)
                    for b in xs_ref:
                        ref_results.append((a + b)._mpf_)
                        ref_results.append((a - b)._mpf_)
                        ref_results.append((a * b)._mpf_)
                        if b != 0:
                            ref_results.append((a / b)._mpf_)

                sys._set_mpmath_opt(True)
                for _ in range(5):
                    xs_opt = [mpf(s) for s in vals_str]
                    opt_results = []
                    for a in xs_opt:
                        opt_results.append((-a)._mpf_)
                        opt_results.append(abs(a)._mpf_)
                        for b in xs_opt:
                            opt_results.append((a + b)._mpf_)
                            opt_results.append((a - b)._mpf_)
                            opt_results.append((a * b)._mpf_)
                            if b != 0:
                                opt_results.append((a / b)._mpf_)
                    assert opt_results == ref_results, f"Arithmetic mismatch at dps={dps}, rnd={rnd}"
    mp.dps = 15
    mp.rounding = 'n'

    # 4. Special values (inf, -inf, nan, 0) & ZeroDivisionError
    special_strs = ["0", "1", "-1", "2.5", "-2.5", "inf", "-inf", "nan"]
    sys._set_mpmath_opt(False)
    sp_ref = [mpf(s) for s in special_strs]
    sp_ops_ref = []
    for a in sp_ref:
        sp_ops_ref.append((-a)._mpf_)
        for b in sp_ref:
            sp_ops_ref.append((a + b)._mpf_)
            sp_ops_ref.append((a - b)._mpf_)
            sp_ops_ref.append((a * b)._mpf_)
            try:
                sp_ops_ref.append((a / b)._mpf_)
            except ZeroDivisionError:
                sp_ops_ref.append("ZDE")
            sp_ops_ref.append((a == b, a != b, a < b, a <= b, a > b, a >= b))

    sys._set_mpmath_opt(True)
    for _ in range(10):
        sp_opt = [mpf(s) for s in special_strs]
        sp_ops_opt = []
        for a in sp_opt:
            sp_ops_opt.append((-a)._mpf_)
            for b in sp_opt:
                sp_ops_opt.append((a + b)._mpf_)
                sp_ops_opt.append((a - b)._mpf_)
                sp_ops_opt.append((a * b)._mpf_)
                try:
                    sp_ops_opt.append((a / b)._mpf_)
                except ZeroDivisionError:
                    sp_ops_opt.append("ZDE")
                sp_ops_opt.append((a == b, a != b, a < b, a <= b, a > b, a >= b))
        assert sp_ops_opt == sp_ops_ref, "Special value or comparison mismatch"

    # 5. Mixed mpf + int/float arithmetic and comparisons
    mixed_scalars = [0, 1, -1, 42, -999999999999999999999, 0.0, 1.5, -3.25, float('inf'), float('-inf'), float('nan')]
    base_mpfs = [mpf("0"), mpf("1.5"), mpf("-3.25"), mpf("1e50"), mpf("inf"), mpf("-inf"), mpf("nan")]
    sys._set_mpmath_opt(False)
    mixed_ref = []
    for a in base_mpfs:
        for s in mixed_scalars:
            mixed_ref.append((a + s)._mpf_)
            mixed_ref.append((s + a)._mpf_)
            mixed_ref.append((a - s)._mpf_)
            mixed_ref.append((s - a)._mpf_)
            mixed_ref.append((a * s)._mpf_)
            mixed_ref.append((s * a)._mpf_)
            try:
                mixed_ref.append((a / s)._mpf_)
            except ZeroDivisionError:
                mixed_ref.append("ZDE")
            try:
                mixed_ref.append((s / a)._mpf_)
            except ZeroDivisionError:
                mixed_ref.append("ZDE")
            mixed_ref.append((a == s, a != s, a < s, a <= s, a > s, a >= s))
            mixed_ref.append((s == a, s != a, s < a, s <= a, s > a, s >= a))

    sys._set_mpmath_opt(True)
    for _ in range(10):
        mixed_opt = []
        for a in base_mpfs:
            for s in mixed_scalars:
                mixed_opt.append((a + s)._mpf_)
                mixed_opt.append((s + a)._mpf_)
                mixed_opt.append((a - s)._mpf_)
                mixed_opt.append((s - a)._mpf_)
                mixed_opt.append((a * s)._mpf_)
                mixed_opt.append((s * a)._mpf_)
                try:
                    mixed_opt.append((a / s)._mpf_)
                except ZeroDivisionError:
                    mixed_opt.append("ZDE")
                try:
                    mixed_opt.append((s / a)._mpf_)
                except ZeroDivisionError:
                    mixed_opt.append("ZDE")
                mixed_opt.append((a == s, a != s, a < s, a <= s, a > s, a >= s))
                mixed_opt.append((s == a, s != a, s < a, s <= a, s > a, s >= a))
        assert mixed_opt == mixed_ref, "Mixed int/float arithmetic or comparison mismatch"

    # 6. Elementary & special functions (exp_basecase, exp, sin, cos, log, zeta, besselj)
    for dps in (15, 50, 100):
        with mp.workdps(dps):
            sys._set_mpmath_opt(False)
            ref_fn = [
                mp.exp(mpf("0.75"))._mpf_,
                mp.exp(mpf("-0.75"))._mpf_,
                mp.exp(mpf("10.5"))._mpf_,
                mp.sin(mpf("1.234"))._mpf_,
                mp.cos(mpf("1.234"))._mpf_,
                mp.log(mpf("2.71828"))._mpf_,
                mp.zeta(mpf("2.5"))._mpf_,
                mp.besselj(1, mpf("1.5"))._mpf_,
            ]
            sys._set_mpmath_opt(True)
            for _ in range(5):
                opt_fn = [
                    mp.exp(mpf("0.75"))._mpf_,
                    mp.exp(mpf("-0.75"))._mpf_,
                    mp.exp(mpf("10.5"))._mpf_,
                    mp.sin(mpf("1.234"))._mpf_,
                    mp.cos(mpf("1.234"))._mpf_,
                    mp.log(mpf("2.71828"))._mpf_,
                    mp.zeta(mpf("2.5"))._mpf_,
                    mp.besselj(1, mpf("1.5"))._mpf_,
                ]
                assert opt_fn == ref_fn, f"Elementary/special function mismatch at dps={dps}"

    # 7. Matrix indexing, assignment, multiplication, and lu_solve
    sys._set_mpmath_opt(False)
    A_ref = matrix([[2.0, 1.0, -1.0], [-3.0, -1.0, 2.0], [-2.0, 1.0, 2.0]])
    b_ref = matrix([8.0, -11.0, -3.0])
    x_ref = mp.lu_solve(A_ref, b_ref)
    sys._set_mpmath_opt(True)
    for _ in range(10):
        A_opt = matrix([[2.0, 1.0, -1.0], [-3.0, -1.0, 2.0], [-2.0, 1.0, 2.0]])
        b_opt = matrix([8.0, -11.0, -3.0])
        x_opt = mp.lu_solve(A_opt, b_opt)
        assert [x_opt[i, 0]._mpf_ for i in range(3)] == [x_ref[i, 0]._mpf_ for i in range(3)]
        # Verify setting to zero deletes from _matrix__data and invalidates _LU
        A_opt._LU = "dummy"
        A_opt[0, 0] = mpf(0)
        assert (0, 0) not in A_opt._matrix__data
        assert A_opt._LU is None
        assert A_opt[0, 0] == mpf(0)

    # 8. Monkey-patching _mpf.__add__ and _mpf.__eq__ must deoptimize immediately
    x = mpf("1.5")
    y = mpf("2.5")
    for _ in range(20):
        assert x + y == mpf("4.0")
        assert (x == y) is False

    orig_add = _mpf.__add__
    orig_eq = _mpf.__eq__
    try:
        _mpf.__add__ = lambda self, other: "patched_add"
        _mpf.__eq__ = lambda self, other: "patched_eq"
        assert (x + y) == "patched_add", "Monkey-patched _mpf.__add__ was bypassed!"
        assert (x == y) == "patched_eq", "Monkey-patched _mpf.__eq__ was bypassed!"
    finally:
        _mpf.__add__ = orig_add
        _mpf.__eq__ = orig_eq

    for _ in range(20):
        assert x + y == mpf("4.0")
        assert (x == y) is False

    print("All adversarial correctness & safety tests PASSED!")


# =========================================================================
# Benchmark Workloads
# =========================================================================

def bench_1_mpf_arith_dps15(iters=5000):
    mp.dps = 15
    a = mpf("1.23456789012345")
    b = mpf("2.34567890123456")
    c = mpf("0.98765432109876")
    acc = mpf("0.0")
    for _ in range(iters):
        t1 = a + b
        t2 = t1 - c
        t3 = t2 * a
        t4 = t3 / b
        acc = acc + t4 - t2
    return acc


def bench_2_mpf_mixed_arith(iters=5000):
    mp.dps = 15
    a = mpf("1.23456789012345")
    acc = mpf("0.0")
    for i in range(1, iters + 1):
        t1 = a + i
        t2 = t1 * 0.5
        t3 = 3 - t2
        t4 = i / a
        acc = acc + t3 + t4
    return acc


def bench_3_mpf_high_prec_dps100(iters=3000):
    with mp.workdps(100):
        a = mp.pi
        b = mp.e
        c = mp.sqrt(2)
        acc = mpf(0)
        for _ in range(iters):
            t1 = a + b
            t2 = t1 - c
            t3 = t2 * a
            t4 = t3 / b
            acc = acc + t4 - t2
        return acc


def bench_4_mpf_comparisons_sort(iters=500):
    mp.dps = 15
    vals = [mpf(i * 0.618033988749895 - int(i * 0.618033988749895)) for i in range(60)]
    count = 0
    for _ in range(iters):
        s = sorted(vals)
        for j in range(len(s) - 1):
            if s[j] <= s[j + 1] and s[j] < s[j + 1] and not (s[j] == s[j + 1]):
                count += 1
    return count


def bench_5_mpf_transcendentals(iters=600):
    mp.dps = 15
    xs = [mpf(0.1 + 0.03 * i) for i in range(20)]
    acc = mpf(0)
    for _ in range(iters // 20):
        for x in xs:
            acc = acc + mp.exp(x) + mp.log(x) + mp.sin(x) + mp.cos(x)
    return acc


def bench_6_zeta_besselj(iters=80):
    mp.dps = 15
    xs = [mpf("2.5"), mpf("3.5"), mpf("4.25"), mpf("5.75")]
    acc = mpf(0)
    for _ in range(iters // 4):
        for x in xs:
            acc = acc + mp.zeta(x) + mp.besselj(1, x)
    return acc


def bench_7_quad_integration(iters=25):
    mp.dps = 15
    f = lambda t: mp.exp(-t * t) * mp.cos(t)
    acc = mpf(0)
    for _ in range(iters):
        acc = acc + mp.quad(f, [0, 2])
    return acc


def bench_8_matrix_mul_lu_solve(iters=25):
    mp.dps = 15
    n = 6
    A = matrix([[mpf(1.0 / (i + j + 1) + (2.0 if i == j else 0.0)) for j in range(n)] for i in range(n)])
    B = matrix([[mpf((i + 1) * 0.25 - (j + 1) * 0.1) for j in range(n)] for i in range(n)])
    b = matrix([mpf(i + 1) for i in range(n)])
    acc = mpf(0)
    for _ in range(iters):
        C = A * B
        x = mp.lu_solve(A, b)
        acc = acc + C[0, 0] + x[0, 0]
    return acc


WORKLOADS = [
    ("1. mpf arithmetic loop (+,-,*,/, dps=15)", bench_1_mpf_arith_dps15),
    ("2. mpf mixed int/float arithmetic (dps=15)", bench_2_mpf_mixed_arith),
    ("3. mpf high-precision arithmetic (dps=100)", bench_3_mpf_high_prec_dps100),
    ("4. mpf comparisons & sorted() (==,<,<=,>)", bench_4_mpf_comparisons_sort),
    ("5. mpmath.exp/log/sin/cos evaluation loop", bench_5_mpf_transcendentals),
    ("6. mpmath.zeta & mpmath.besselj special fns", bench_6_zeta_besselj),
    ("7. mpmath.quad numerical integration", bench_7_quad_integration),
    ("8. mpmath.matrix multiply & lu_solve", bench_8_matrix_mul_lu_solve),
]


def measure(fn, enabled, warmup=2, repeats=5):
    sys._set_mpmath_opt(enabled)
    for _ in range(warmup):
        res = fn()
    times = []
    for _ in range(repeats):
        t0 = time.perf_counter()
        res = fn()
        t1 = time.perf_counter()
        times.append((t1 - t0) * 1000.0)
    return statistics.median(times), res


def run_benchmarks():
    jit_status = os.environ.get("PYTHON_JIT", "0")
    print(f"\n=== Ecosystem #3 (mpmath 1.3.0) A/B Benchmarks (PYTHON_JIT={jit_status}) ===")
    print(f"{'Workload':<46} | {'Opt OFF (ms)':>12} | {'Opt ON (ms)':>12} | {'Speedup':>9}")
    print("-" * 88)
    speedups = []
    for name, fn in WORKLOADS:
        t_off, res_off = measure(fn, False)
        t_on, res_on = measure(fn, True)
        if hasattr(res_off, "_mpf_"):
            assert res_off._mpf_ == res_on._mpf_, f"Result mismatch on {name}: {res_off._mpf_} != {res_on._mpf_}"
        else:
            assert res_off == res_on, f"Result mismatch on {name}: {res_off} != {res_on}"
        sp = t_off / t_on
        speedups.append(sp)
        print(f"{name:<46} | {t_off:12.2f} | {t_on:12.2f} | {sp:8.2f}x")
    geomean = statistics.geometric_mean(speedups)
    print("-" * 88)
    print(f"{'Geometric Mean Speedup':<46} | {'':>12} | {'':>12} | {geomean:8.2f}x\n")


if __name__ == "__main__":
    run_adversarial_tests()
    run_benchmarks()
