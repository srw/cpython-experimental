"""
Benchmark and Adversarial Soundness Suite for Phase 27:
The 5 Core Language-Level Runtime Multipliers (sys._set_lang_opt).

Tests & benchmarks both Tier 1 (PYTHON_JIT=0) and Tier 2 (PYTHON_JIT=1) with
sys._set_lang_opt(0) (baseline) vs sys._set_lang_opt(1) (enabled):
  1. Higher-Order Builtins + Bytecode-Lifted Lambda Micro-Evaluator
     (sorted, list.sort, min, max, map, filter)
  2. Zero-Allocation Generator Expression Stream Fusion
     (sum, any, all, min, max, list, tuple over <genexpr>)
  3. PEP 709 List Comprehension Pre-Sizing & Fused C Comprehension Loop
     ([expr for x in seq if cond] over list, tuple, range)
  4. Fused FOR_ITER + UNPACK_SEQUENCE 2
     (for i, x in enumerate(seq), for k, v in d.items(), for a, b in zip(a, b))
  5. Polymorphic Inline Caches (PICs) for OOP & Numeric Tower (int + float)
"""

import math
import os
import statistics
import sys
import time


class Item:
    __slots__ = ("id", "score", "weight", "name")

    def __init__(self, i, score, weight, name):
        self.id = i
        self.score = score
        self.weight = weight
        self.name = name


class Circle:
    __slots__ = ("r", "bias")

    def __init__(self, r, bias):
        self.r = r
        self.bias = bias

    def area(self):
        return 3.141592653589793 * self.r * self.r

    @property
    def scale(self):
        return self.r * 2.0 + self.bias


class Rect:
    __slots__ = ("w", "h", "bias")

    def __init__(self, w, h, bias):
        self.w = w
        self.h = h
        self.bias = bias

    def area(self):
        return self.w * self.h

    @property
    def scale(self):
        return (self.w + self.h) + self.bias


class Triangle:
    def __init__(self, b, h, bias):
        self.b = b
        self.h = h
        self.bias = bias

    def area(self):
        return 0.5 * self.b * self.h

    @property
    def scale(self):
        return (self.b + self.h) * 0.5 + self.bias


def run_soundness_suite():
    for mode in (0, 1):
        sys._set_lang_opt(mode)

        # --- 1. Lambda Micro-Evaluator & Higher-Order Builtins ---
        items = [Item(i, (i * 37) % 101 - 50, i % 7 + 1, f"item_{i}") for i in range(60)]
        s1 = sorted(items, key=lambda x: x.score * x.weight - x.id)
        s2 = sorted(items, key=lambda x: (x.weight, -x.score, x.id))
        s3 = sorted(items, key=lambda x: abs(x.score) if x.score < 0 else x.score + 1)
        m_min = min(items, key=lambda x: x.score * 2 + x.weight)
        m_max = max(items, key=lambda x: x.score * 2 + x.weight)
        mapped = list(map(lambda x: x.score * x.weight + 1, items))
        filtered = list(filter(lambda x: x.score > 0 and (x.weight & 1) == 1, items))
        range_map = list(map(lambda x: x * x + 3, range(40)))
        range_filt = list(filter(lambda x: x % 3 == 0, range(40)))
        sum_map = sum(map(lambda x: x * 2 + 1, range(50)))

        if mode == 0:
            ref_1 = ([x.id for x in s1], [x.id for x in s2], [x.id for x in s3],
                     m_min.id, m_max.id, mapped, [x.id for x in filtered],
                     range_map, range_filt, sum_map)
        else:
            got_1 = ([x.id for x in s1], [x.id for x in s2], [x.id for x in s3],
                     m_min.id, m_max.id, mapped, [x.id for x in filtered],
                     range_map, range_filt, sum_map)
            assert got_1 == ref_1, f"Multiplier 1 mismatch: {got_1} != {ref_1}"

        # Closure cell mutation test
        factor = 3
        fn_closure = lambda x: x * factor + 1
        assert list(map(fn_closure, [1, 2, 3])) == [4, 7, 10]
        factor = -2
        assert list(map(fn_closure, [1, 2, 3])) == [-1, -3, -5]

        # Exception inside keyfunc mid-sort / mid-map
        try:
            sorted([4, 2, 0, 1], key=lambda x: 100 // x)
            assert False, "Expected ZeroDivisionError in sorted()"
        except ZeroDivisionError:
            pass

        # List mutation during sort
        mut_list = [3, 1, 4, 2]
        try:
            mut_list.sort(key=lambda x: (mut_list.append(99), x)[1])
            assert False, "Expected ValueError on list mutation during sort"
        except ValueError:
            pass

        # --- 2. Generator Expression Stream Fusion ---
        nums = [i - 25 for i in range(80)]
        g_sum = sum(x * x + 2 * x for x in nums if x > -10)
        g_any_t = any(x > 40 for x in nums)
        g_any_f = any(x > 1000 for x in nums)
        g_all_t = all(x >= -25 for x in nums)
        g_all_f = all(x > 0 for x in nums)
        g_min = min(x * 3 - 5 for x in nums if x % 2 == 0)
        g_max = max(x * 3 - 5 for x in nums if x % 2 == 0)
        g_list = list(x * 2 + 1 for x in nums if x > 0)
        g_tuple = tuple(x * x for x in range(25) if x & 1)

        if mode == 0:
            ref_2 = (g_sum, g_any_t, g_any_f, g_all_t, g_all_f, g_min, g_max, g_list, g_tuple)
        else:
            got_2 = (g_sum, g_any_t, g_any_f, g_all_t, g_all_f, g_min, g_max, g_list, g_tuple)
            assert got_2 == ref_2, f"Multiplier 2 mismatch: {got_2} != {ref_2}"

        # Bound generator exhaustion check
        gen_bound = (x * 2 for x in [10, 20, 30])
        assert sum(gen_bound) == 120
        assert list(gen_bound) == []
        assert next(gen_bound, "exhausted") == "exhausted"

        # Partially consumed generator check
        gen_part = (x + 1 for x in [10, 20, 30, 40])
        assert next(gen_part) == 11
        assert sum(gen_part) == (21 + 31 + 41)
        assert list(gen_part) == []

        # Bigint overflow inside sum(gen)
        big_vals = [10**16, 10**16, 10**16]
        assert sum(x * x for x in big_vals) == 3 * (10**32)

        # Exception inside genexpr
        gen_err = (100 // x for x in [5, 2, 0, 1])
        try:
            sum(gen_err)
            assert False, "Expected ZeroDivisionError in sum(gen)"
        except ZeroDivisionError:
            assert list(gen_err) == []

        # --- 3. PEP 709 List Comprehension Pre-Sizing & Fused Loop ---
        x = "outer_sentinel"
        c_list = [x * 3 + 1 for x in nums if (x & 1) == 0]
        assert x == "outer_sentinel", f"Comprehension leaked loop var: {x}"
        c_range = [i * i - i for i in range(60) if i % 3 != 0]
        c_attr = [it.score + it.weight for it in items if it.score >= 0]
        c_ternary = [x if x > 0 else -x for x in nums]

        if mode == 0:
            ref_3 = (c_list, c_range, c_attr, c_ternary)
        else:
            got_3 = (c_list, c_range, c_attr, c_ternary)
            assert got_3 == ref_3, f"Multiplier 3 mismatch: {got_3} != {ref_3}"

        try:
            _ = [100 // v for v in [4, 2, 0, 1]]
            assert False, "Expected ZeroDivisionError in comprehension"
        except ZeroDivisionError:
            pass

        # --- 4. Fused FOR_ITER + UNPACK_SEQUENCE 2 ---
        enum_acc = 0
        for idx, val in enumerate(nums, start=-10):
            enum_acc += idx * val
        d_test = {f"k_{i}": i * 7 for i in range(50)}
        dict_acc = 0
        for k, v in d_test.items():
            dict_acc += len(k) + v
        zip_acc = 0
        for a, b in zip(nums, range(10, 60)):
            zip_acc += a * b

        if mode == 0:
            ref_4 = (enum_acc, dict_acc, zip_acc)
        else:
            got_4 = (enum_acc, dict_acc, zip_acc)
            assert got_4 == ref_4, f"Multiplier 4 mismatch: {got_4} != {ref_4}"

        # Dict mutation during iteration must raise RuntimeError
        d_mut = {"a": 1, "b": 2, "c": 3}
        try:
            for k, v in d_mut.items():
                d_mut["new_key"] = 99
            assert False, "Expected RuntimeError on dict mutation"
        except RuntimeError:
            pass

        # zip(strict=True) unequal lengths must raise ValueError
        try:
            for a, b in zip([1, 2, 3], [4, 5], strict=True):
                pass
            assert False, "Expected ValueError on zip(strict=True)"
        except ValueError:
            pass

        # --- 5. Polymorphic OOP & Mixed Int/Float Numeric Tower ---
        shapes = [
            Circle(2.5, 1),
            Rect(3.0, 4.0, 2),
            Triangle(6.0, 3.0, 3),
        ] * 20
        poly_acc = 0.0
        for s in shapes:
            val = s.area() + s.scale
            if val > 10:
                poly_acc += val * 2 - 1
            elif val <= 5:
                poly_acc += val / 2
            else:
                poly_acc += 1 + val

        if mode == 0:
            ref_5 = poly_acc
        else:
            assert math.isclose(poly_acc, ref_5, rel_tol=1e-12, abs_tol=1e-12), (
                f"Multiplier 5 mismatch: {poly_acc} != {ref_5}"
            )

        # Monkeypatch class method and verify PIC invalidation
        orig_area = Rect.area
        try:
            Rect.area = lambda self: -100.0
            patched_sum = sum(s.area() for s in shapes[:3])
            expected_patched = shapes[0].area() - 100.0 + shapes[2].area()
            assert math.isclose(patched_sum, expected_patched, rel_tol=1e-12)
        finally:
            Rect.area = orig_area

        # Mixed int/float NaN and Inf comparisons
        nan = float("nan")
        inf = float("inf")
        assert not (nan < 5) and not (5 < nan) and not (nan == 5) and (nan != 5)
        assert (inf > 1000) and (-inf < -1000)

    sys._set_lang_opt(1)


# =========================================================================
# 6 Core Benchmarks
# =========================================================================

def make_benchmark_data():
    items = [
        Item(i, ((i * 73) % 200) - 100, (i % 9) + 1, f"n_{i}")
        for i in range(600)
    ]
    nums = [((i * 41) % 300) - 100 for i in range(800)]
    d_items = {f"key_{i}": (i * 13) % 500 for i in range(600)}
    shapes = []
    for i in range(600):
        r = i % 3
        if r == 0:
            shapes.append(Circle(float((i % 15) + 1), i & 7))
        elif r == 1:
            shapes.append(Rect(float((i % 11) + 1), float((i % 7) + 2), i & 7))
        else:
            shapes.append(Triangle(float((i % 13) + 1), float((i % 9) + 2), i & 7))
    return items, nums, d_items, shapes


def bench_1_higher_order_lambda(items, nums):
    s1 = sorted(items, key=lambda x: x.score * x.weight - x.id)
    s2 = sorted(items, key=lambda x: (x.weight, -x.score))
    mn = min(items, key=lambda x: x.score * 3 + x.weight)
    mx = max(items, key=lambda x: x.score * 3 + x.weight)
    mp = list(map(lambda x: x * 3 + 7, nums))
    fl = list(filter(lambda x: x > 0 and (x & 1) == 0, nums))
    return s1[0].id + s2[0].id + mn.id + mx.id + mp[0] + len(fl)


def bench_2_genexpr_fusion(nums, items):
    s_quad = sum(x * x + 3 * x - 5 for x in nums if x > -50)
    s_attr = sum(it.score * it.weight for it in items if it.score > 0)
    b_any = any(x > 250 for x in nums)
    b_all = all(x >= -100 for x in nums)
    v_min = min(x * 2 - 11 for x in nums if x > 0)
    v_max = max(x * 2 - 11 for x in nums if x > 0)
    return s_quad + s_attr + int(b_any) + int(b_all) + v_min + v_max


def bench_3_list_comprehension(nums, items):
    c1 = [x * 3 + 1 for x in nums if (x & 1) == 0]
    c2 = [i * i + 2 * i for i in range(600) if i % 3 != 0]
    c3 = [it.score * it.weight + it.id for it in items if it.score >= 0]
    return c1[0] + c2[0] + c3[0] + len(c1) + len(c2) + len(c3)


def bench_4_iter_unpack2(nums, d_items):
    acc = 0
    for i, x in enumerate(nums):
        acc += i + x
    for k, v in d_items.items():
        acc += v
    for a, b in zip(nums, nums):
        acc += a + b
    return acc


def bench_5_polymorphic_oop_numeric(shapes):
    total = 0.0
    for s in shapes:
        val = s.area() + s.scale
        if val > 50:
            total = total + val * 2 - 3
        elif val >= 15:
            total = total + val / 2 + 1
        else:
            total = total + 5 - val
    return total


def bench_6_combined_pipeline(items, nums, d_items, shapes):
    # Idiomatic end-to-end Python analytics pipeline exercising all 5 multipliers
    active_scores = [it.score * it.weight for it in items if it.score > -20]
    top_item = max(items, key=lambda x: x.score * x.weight)
    norm_sum = sum(x * x for x in active_scores if x > 0)
    weighted = 0.0
    for idx, s in enumerate(shapes):
        a = s.area() + idx
        if a > 20:
            weighted += a * 2
    dict_bonus = sum(v * 2 for v in d_items.values() if v > 100)
    return norm_sum + top_item.id + int(weighted) + dict_bonus


def time_workload(fn, args, iters=120, repeats=5):
    # Warmup
    for _ in range(15):
        fn(*args)
    samples = []
    for _ in range(repeats):
        t0 = time.perf_counter()
        for _ in range(iters):
            fn(*args)
        t1 = time.perf_counter()
        samples.append((t1 - t0) * 1000.0 / iters)
    return statistics.median(samples)


def main():
    run_soundness_suite()
    items, nums, d_items, shapes = make_benchmark_data()

    workloads = [
        ("1_higher_order_lambda", bench_1_higher_order_lambda, (items, nums), 120),
        ("2_genexpr_fusion", bench_2_genexpr_fusion, (nums, items), 150),
        ("3_list_comprehension", bench_3_list_comprehension, (nums, items), 150),
        ("4_iter_unpack2", bench_4_iter_unpack2, (nums, d_items), 150),
        ("5_polymorphic_oop_numeric", bench_5_polymorphic_oop_numeric, (shapes,), 150),
        ("6_combined_pipeline", bench_6_combined_pipeline, (items, nums, d_items, shapes), 120),
    ]

    jit_mode = os.environ.get("PYTHON_JIT", "0")
    print(f"=== Phase 27 Language Multipliers Benchmark (PYTHON_JIT={jit_mode}) ===")
    print("Soundness suite: PASSED (100% parity + adversarial checks)")
    print(f"{'Benchmark':<28} {'Opt=0 (ms)':>12} {'Opt=1 (ms)':>12} {'Speedup':>10}")
    print("-" * 66)

    ratios = []
    for name, fn, args, iters in workloads:
        sys._set_lang_opt(0)
        res0 = fn(*args)
        t0 = time_workload(fn, args, iters=iters)

        sys._set_lang_opt(1)
        res1 = fn(*args)
        t1 = time_workload(fn, args, iters=iters)

        if isinstance(res0, float):
            assert math.isclose(res0, res1, rel_tol=1e-12, abs_tol=1e-12), f"{name}: {res0} != {res1}"
        else:
            assert res0 == res1, f"{name}: {res0} != {res1}"

        speedup = t0 / t1
        ratios.append(speedup)
        print(f"{name:<28} {t0:>12.4f} {t1:>12.4f} {speedup:>9.2f}x")

    geomean = math.exp(sum(math.log(r) for r in ratios) / len(ratios))
    print("-" * 66)
    print(f"{'GEOMETRIC MEAN':<28} {'':>12} {'':>12} {geomean:>9.2f}x")


if __name__ == "__main__":
    main()
