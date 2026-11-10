"""
Phase 28 Benchmark & Adversarial Soundness Suite:
Empirical Stdlib Corpus Meta-Optimizations (`sys._set_stdlib_meta_opt`)
"""

import collections.abc
import math
import os
import sys
import time


# ============================================================================
# 1. Zero-Frame Function Shape Engine & 1-Hop Delegation
# ============================================================================

class InnerStore:
    def __init__(self, data, items):
        self.val = 42
        self._data = data
        self._items = items


class StdlibWrapper:
    def __init__(self, a, b, c):
        self.a = a
        self.b = b
        self.c = c

    def get_a(self):
        return self.a

    def get_nested_val(self):
        return self.b.val

    def set_a(self, v):
        self.a = v

    def const_tag(self):
        return 7

    def delegate_get(self, k, default):
        return self.b._data.get(k, default)

    def delegate_append(self, x):
        return self.b._items.append(x)


def make_bench_1():
    backing_dict = {"k0": 10, "k1": 20, "k2": 30, "k3": 40}
    backing_list = []
    inner = InnerStore(backing_dict, backing_list)
    w = StdlibWrapper(1, inner, 3)

    def run_1(iters):
        acc = 0
        for i in range(iters):
            w.set_a(i)
            acc += w.get_a()
            acc += w.get_nested_val()
            acc += w.const_tag()
            acc += w.delegate_get("k1", 0)
            acc += w.delegate_get("missing", 5)
            if (i & 63) == 0:
                backing_list.clear()
            w.delegate_append(i)
        return acc + len(backing_list)

    return run_1


# ============================================================================
# 2. Zero-Allocation EAFP `try: ... except KeyError / AttributeError / IndexError:`
# ============================================================================

class EAFPNode:
    def __init__(self, x):
        self.present = x


def make_bench_2():
    d = {i: i * 3 for i in range(0, 100, 2)}  # 50% hit, 50% miss
    keys = [i % 100 for i in range(200)]
    node = EAFPNode(17)
    lst = [10, 20, 30, 40, 50]

    def run_2(iters):
        total = 0
        for _ in range(iters):
            for k in keys:
                try:
                    v = d[k]
                except KeyError:
                    v = -1
                total += v
                try:
                    a = node.missing_attr
                except AttributeError:
                    a = 2
                total += a
                try:
                    elem = lst[k]
                except IndexError:
                    elem = 3
                total += elem
        return total

    return run_2


# ============================================================================
# 3. Tuple-Aware `isinstance`, Zero-Exception `hasattr` & `getattr`
# ============================================================================

class ConfigObj:
    def __init__(self, host, port):
        self.host = host
        self.port = port


def make_bench_3():
    items = [1, "hello", 3.5, b"bytes", None, [1, 2], 42, "world"]
    cfg = ConfigObj("localhost", 8080)

    def run_3(iters):
        acc = 0
        for _ in range(iters):
            for x in items:
                if isinstance(x, (int, float, str, bytes)):
                    acc += 1
                if isinstance(x, (list, tuple, dict, set)):
                    acc += 2
            if hasattr(cfg, "host"):
                acc += 1
            if hasattr(cfg, "missing_option"):
                acc += 10
            acc += getattr(cfg, "port", 80)
            acc += getattr(cfg, "timeout", 30)
        return acc

    return run_3


# ============================================================================
# 4. Imperative `for` + `if` + `out.append(expr)` Loop Vectorization
# ============================================================================

def make_bench_4():
    data = [(i % 200) - 100 for i in range(1000)]

    def run_4(iters):
        total_len = 0
        for _ in range(iters):
            out = []
            for x in data:
                if x > 0:
                    out.append(x * 2 + 1)
            total_len += len(out) + out[0] + out[-1]
        return total_len

    return run_4


# ============================================================================
# 5. Inline `dict.get`, `dict.setdefault`, `str.startswith` / `str.endswith`
# ============================================================================

def make_bench_5():
    d = {f"key_{i}": i for i in range(0, 100, 2)}
    probe_keys = [f"key_{i}" for i in range(100)]
    urls = [
        "https://python.org/doc/index.html",
        "http://example.com/script.py",
        "ftp://files.example.org/archive.tar.gz",
        "mailto:user@example.com",
        "file:///usr/local/lib/module.py",
    ]
    prefixes = ("http://", "https://", "ftp://")

    def run_5(iters):
        acc = 0
        for _ in range(iters):
            for k in probe_keys:
                acc += d.get(k, -1)
                acc += d.setdefault(k, 99)
            for u in urls:
                if u.startswith(prefixes):
                    acc += 1
                if u.startswith("https://"):
                    acc += 2
                if u.endswith(".py"):
                    acc += 3
                if u.endswith((".py", ".html")):
                    acc += 4
        return acc

    return run_5


# ============================================================================
# 6. Combined Stdlib Data-Processing Pipeline
# ============================================================================

class RecordReader:
    def __init__(self, env, cache):
        self._env = env
        self._cache = cache

    def get_env(self, k, default):
        return self._env.get(k, default)

    def cache_count(self):
        return self._cache.val


def make_bench_6():
    env = {f"k{i}": i * 10 for i in range(0, 60, 2)}
    inner = InnerStore(env, [])
    reader = RecordReader(env, inner)
    cfg = ConfigObj("prod", 443)
    raw_values = [i - 25 for i in range(60)]
    keys = [f"k{i}" for i in range(60)]

    def run_6(iters):
        grand = 0
        for _ in range(iters):
            acc = 0
            for k in keys:
                try:
                    v = env[k]
                except KeyError:
                    v = reader.get_env(k, 1)
                acc += v
                if k.startswith(("k1", "k2")) and not k.endswith("9"):
                    acc += getattr(cfg, "port", 80)
                    if not hasattr(cfg, "tls_verify"):
                        acc += reader.cache_count()
            filtered = []
            for x in raw_values:
                if x > 0:
                    filtered.append(x * 3 + 1)
            if isinstance(acc, (int, float)):
                grand += acc + len(filtered)
        return grand

    return run_6


# ============================================================================
# Adversarial & Soundness Verification Suite
# ============================================================================

def run_soundness_tests():
    sys._set_stdlib_meta_opt(True)

    # 1. Function shape soundness: warmup, __code__ replacement, property descriptor on set_attr, polymorphic >4 types
    class PropTarget:
        def __init__(self):
            self.x = 10
        def get_x(self):
            return self.x
        def set_x(self, v):
            self.x = v

    pt = PropTarget()
    for i in range(100):
        pt.set_x(i)
        assert pt.get_x() == i

    # Add a property named 'x' on PropTarget AFTER warmup; set_x and get_x must respect the data descriptor!
    log = []
    PropTarget.x = property(
        lambda self: (log.append("get"), 777)[1],
        lambda self, v: log.append(("set", v)),
    )
    assert pt.get_x() == 777
    pt.set_x(123)
    assert ("set", 123) in log

    # Mutating __code__ on a function shape must immediately invalidate fast path
    def f_const(a):
        return 111
    for _ in range(100):
        assert f_const(1) == 111
    def f_const_new(a):
        return 222
    f_const.__code__ = f_const_new.__code__
    assert f_const(1) == 222

    # Polymorphic >6 receiver types on FSHAPE_GET_ATTR1
    def poly_get(o):
        return o.v
    classes = [type(f"C{i}", (), {"__init__": lambda self, v: setattr(self, "v", v)}) for i in range(8)]
    objs = [cls(i * 10) for i, cls in enumerate(classes)]
    for _ in range(100):
        for i, o in enumerate(objs):
            assert poly_get(o) == i * 10

    # 2. EAFP soundness:
    # 2a. Non-matching exception inside try block must propagate
    def eafp_type_err(d, k):
        try:
            return d[k]
        except KeyError:
            return -1

    good_d = {"a": 1}
    for _ in range(100):
        assert eafp_type_err(good_d, "missing") == -1
    try:
        eafp_type_err(good_d, [])  # unhashable list -> TypeError, NOT KeyError
        assert False, "Should have raised TypeError"
    except TypeError:
        pass

    # 2b. Custom dict subclass with __missing__ must call __missing__
    class DefaultDictSub(dict):
        def __missing__(self, k):
            return 999
    dds = DefaultDictSub(a=1)
    for _ in range(100):
        assert eafp_type_err(dds, "missing") == 999

    # 2c. Custom __getattr__ must be invoked, not short-circuited as missing
    class DynamicAttr:
        def __init__(self):
            self.real = 5
        def __getattr__(self, name):
            if name == "computed":
                return 42
            raise AttributeError(name)

    def eafp_attr(o):
        try:
            return o.computed
        except AttributeError:
            return -1

    def eafp_attr_missing(o):
        try:
            return o.truly_missing
        except AttributeError:
            return -1

    da = DynamicAttr()
    for _ in range(100):
        assert eafp_attr(da) == 42
        assert eafp_attr_missing(da) == -1

    # 2d. sys.settrace compatibility inside except block
    traced_lines = []
    def tracer(frame, event, arg):
        if event == "line" and frame.f_code.co_name == "eafp_type_err":
            traced_lines.append(frame.f_lineno)
        return tracer

    sys.settrace(tracer)
    try:
        assert eafp_type_err(good_d, "missing") == -1
    finally:
        sys.settrace(None)
    assert len(traced_lines) >= 2, f"Expected line trace events inside except block, got {traced_lines}"

    # 3. Tuple isinstance / hasattr / getattr soundness:
    # 3a. ABCs in tuple isinstance
    for _ in range(100):
        assert isinstance({}, (int, collections.abc.Mapping)) is True
        assert isinstance([], (int, collections.abc.Mapping)) is False

    # 3b. Property raising ValueError vs AttributeError in hasattr / getattr
    class PropErr:
        @property
        def bad_val(self):
            raise ValueError("boom")
        @property
        def bad_attr(self):
            raise AttributeError("missing")

    pe = PropErr()
    for _ in range(100):
        assert hasattr(pe, "bad_attr") is False
        assert getattr(pe, "bad_attr", 123) == 123
        try:
            hasattr(pe, "bad_val")
            assert False, "ValueError must propagate out of hasattr"
        except ValueError:
            pass
        try:
            getattr(pe, "bad_val", 123)
            assert False, "ValueError must propagate out of getattr"
        except ValueError:
            pass

    # 4. Imperative for + if + append soundness:
    # 4a. Subclassed list with custom append
    class CustomList(list):
        def append(self, x):
            super().append(x * 10)

    def loop_append(seq, out):
        for x in seq:
            if x > 0:
                out.append(x + 1)
        return out

    data = [-2, -1, 0, 1, 2, 3]
    for _ in range(100):
        assert loop_append(data, []) == [2, 3, 4]
    cl = CustomList()
    assert loop_append(data, cl) == [20, 30, 40]

    # 4b. Float elements in loop_append
    assert loop_append([-1.5, 0.5, 1.5], []) == [1.5, 2.5]

    # 5. dict.get / dict.setdefault / str.startswith / str.endswith soundness:
    d_test = {"x": 10}
    for _ in range(100):
        assert d_test.get("x") == 10
        assert d_test.get("y") is None
        assert d_test.get("y", 77) == 77
        assert d_test.setdefault("x", 99) == 10
        assert d_test.setdefault("z", 88) == 88
        assert d_test["z"] == 88

    # Non-ASCII unicode strings and invalid prefix types
    u_str = "héllo_world.py"
    for _ in range(100):
        assert u_str.startswith("héllo") is True
        assert u_str.startswith(("abc", "héllo")) is True
        assert u_str.endswith(".py") is True
        assert "abc".startswith("") is True
        assert "abc".endswith("") is True
        assert "ab".startswith("abc") is False
        assert "ab".endswith("abc") is False
    try:
        "hello".startswith(("a", 123))
        assert False, "Should raise TypeError for int in prefix tuple"
    except TypeError:
        pass


def run_benchmarks():
    benchmarks = [
        ("1_func_shapes_delegation", make_bench_1(), 80000),
        ("2_eafp_try_except", make_bench_2(), 1500),
        ("3_isinstance_hasattr_getattr", make_bench_3(), 50000),
        ("4_imperative_for_if_append", make_bench_4(), 600),
        ("5_dict_get_setdefault_startswith", make_bench_5(), 3000),
        ("6_combined_stdlib_pipeline", make_bench_6(), 2500),
    ]

    print("=" * 80)
    print(f"Phase 28: Empirical Stdlib Corpus Meta-Optimizations Benchmark")
    print(f"Python {sys.version.split()[0]} | PYTHON_JIT={os.environ.get('PYTHON_JIT', '0')}")
    print("=" * 80)
    print(f"{'Benchmark':<34} | {'Opt=0 (ms)':>11} | {'Opt=1 (ms)':>11} | {'Speedup':>9}")
    print("-" * 80)

    geomean_log = 0.0
    n_benches = len(benchmarks)

    for name, fn, iters in benchmarks:
        # Warmup and measure with _set_stdlib_meta_opt(False) and _set_lang_opt(False)
        sys._set_stdlib_meta_opt(False)
        sys._set_lang_opt(False)
        res_off = fn(max(10, iters // 20))
        times_off = []
        for _ in range(5):
            t0 = time.perf_counter()
            r = fn(iters)
            t1 = time.perf_counter()
            assert r == res_off or iters != max(10, iters // 20)
            res_off = r
            times_off.append((t1 - t0) * 1000.0)
        times_off.sort()
        med_off = times_off[len(times_off) // 2]

        # Warmup and measure with _set_stdlib_meta_opt(True) and _set_lang_opt(True)
        sys._set_stdlib_meta_opt(True)
        sys._set_lang_opt(True)
        fn(max(64, iters // 20))
        times_on = []
        for _ in range(5):
            t0 = time.perf_counter()
            r_on = fn(iters)
            t1 = time.perf_counter()
            assert r_on == res_off, f"Mismatch in {name}: {r_on} != {res_off}"
            times_on.append((t1 - t0) * 1000.0)
        times_on.sort()
        med_on = times_on[len(times_on) // 2]

        speedup = med_off / med_on
        geomean_log += math.log(speedup)
        print(f"{name:<34} | {med_off:>11.2f} | {med_on:>11.2f} | {speedup:>8.2f}x")

    geomean = math.exp(geomean_log / n_benches)
    print("-" * 80)
    print(f"{'Geometric Mean':<34} | {'':>11} | {'':>11} | {geomean:>8.2f}x")
    print("=" * 80)


if __name__ == "__main__":
    run_soundness_tests()
    print("[OK] All Phase 28 adversarial & soundness tests passed!")
    run_benchmarks()
