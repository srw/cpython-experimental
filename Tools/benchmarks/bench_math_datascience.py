"""
Benchmark & Adversarial Safety Suite for On-The-Fly Math / Data-Science Optimizations:
1. Overloaded Python Math Operators (+, -, *, /, @, +=, -=, *=) on standard & @struct classes
2. Built-in complex number arithmetic with ephemeral in-place reuse
3. Native 1D & 2D typed buffer indexing & storing (memoryview, array.array, bytes, bytearray)
4. Adversarial Python Data-Model safety verification (NotImplemented, __radd__, strict subclass
   precedence, dynamic monkey-patching, aliasing, bounds/readonly/released buffer checks)
"""

import array
import math
import struct
import sys
import time
from strict import strict, struct as strict_struct


# ============================================================================
# Part 1: Adversarial Python Data-Model & Buffer Safety Verification Suite
# ============================================================================

class PatchVec:
    __slots__ = ("x", "y")
    def __init__(self, x, y):
        self.x = x
        self.y = y
    def __add__(self, other):
        return PatchVec(self.x + other.x, self.y + other.y)


class SafeVec:
    __slots__ = ("x",)
    def __init__(self, x):
        self.x = x
    def __add__(self, other):
        if not isinstance(other, SafeVec):
            return NotImplemented
        return SafeVec(self.x + other.x)


class RightAdder:
    __slots__ = ("val",)
    def __init__(self, val):
        self.val = val
    def __radd__(self, other):
        return SafeVec(other.x + self.val * 100.0)


class BaseNum:
    __slots__ = ("v",)
    def __init__(self, v):
        self.v = v
    def __add__(self, other):
        return BaseNum(self.v + other.v)


class SubNum(BaseNum):
    __slots__ = ()
    def __radd__(self, other):
        return SubNum(other.v + self.v + 1000)


class MultiVec:
    __slots__ = ("x", "y")
    def __init__(self, x, y):
        self.x = x
        self.y = y
    def __mul__(self, other):
        if isinstance(other, MultiVec):
            return MultiVec(self.x * other.x, self.y * other.y)
        if isinstance(other, (int, float)):
            return MultiVec(self.x * other, self.y * other)
        return NotImplemented
    def __iadd__(self, other):
        if not isinstance(other, MultiVec):
            return NotImplemented
        self.x += other.x
        self.y += other.y
        return self
    def __truediv__(self, other):
        if isinstance(other, (int, float)):
            return MultiVec(self.x / other, self.y / other)
        if isinstance(other, MultiVec):
            return MultiVec(self.x / other.x, self.y / other.y)
        return NotImplemented
    def __pow__(self, other):
        if isinstance(other, (int, float)):
            return MultiVec(self.x ** other, self.y ** other)
        return NotImplemented
    def __itruediv__(self, other):
        if not isinstance(other, (int, float)):
            return NotImplemented
        self.x /= other
        self.y /= other
        return self


def run_adversarial_safety_tests():
    print("=" * 78)
    print("Running Adversarial Data-Model & Buffer Safety Verification Suite...")
    print("=" * 78)

    # 1. Dynamic monkey-patching of __add__ mid-loop (Tier 1 & Tier 2 invalidation)
    pv1 = PatchVec(1.0, 2.0)
    pv2 = PatchVec(3.0, 4.0)
    acc = 0.0
    for step in range(5000):
        if step == 4500:
            PatchVec.__add__ = lambda self, other: PatchVec(self.x * 10.0 + other.x, self.y * 10.0 + other.y)
        r = pv1 + pv2
        acc += r.x + r.y
    expected = 4500 * (4.0 + 6.0) + 500 * (13.0 + 24.0)
    assert acc == expected, f"Monkey-patch test failed: got {acc}, expected {expected}"
    print("  [PASS] 1. Dynamic monkey-patching of __add__ mid-loop invalidates immediately")

    # 2. NotImplemented fallback to __radd__ (after specialization & in hot loop)
    def add_polymorphic(a, b):
        return a + b

    sv1 = SafeVec(5.0)
    sv2 = SafeVec(7.0)
    ra = RightAdder(3.0)
    # Warm up and specialize on SafeVec + SafeVec (past Tier 2 threshold)
    for _ in range(4500):
        res = add_polymorphic(sv1, sv2)
        assert res.x == 12.0
    # Now pass RightAdder at the specialized call site -> must deopt and call __radd__
    for _ in range(4500):
        res = add_polymorphic(sv1, ra)
        assert res.x == 305.0, f"Expected 305.0 from __radd__, got {res}"
    print("  [PASS] 2. NotImplemented fallback to __radd__ preserved after specialization")

    # 3. Strict subclass __radd__ precedence over base __add__
    def add_hierarchy(a, b):
        return a + b

    b1 = BaseNum(10)
    b2 = BaseNum(20)
    sub = SubNum(30)
    for _ in range(4500):
        assert add_hierarchy(b1, b2).v == 30
    # BaseNum + SubNum MUST call SubNum.__radd__ (returning 1040, type SubNum)
    for _ in range(4500):
        r = add_hierarchy(b1, sub)
        assert type(r) is SubNum and r.v == 1040, f"Subclass __radd__ precedence broken: {type(r)}, {r.v}"
    print("  [PASS] 3. Strict subclass __radd__ precedence over base __add__ preserved")

    # 4. Unsupported operand types raise TypeError
    for bad in ("invalid", object(), None):
        try:
            _ = add_polymorphic(sv1, bad)
        except TypeError:
            pass
        else:
            raise AssertionError(f"Expected TypeError for SafeVec + {bad!r}")
    print("  [PASS] 4. Unsupported operand types raise exact TypeError")

    # 5. Multi-type isinstance(other, (int, float)), /, /=, **, & aliasing (v += v)
    mv_a = MultiVec(2.0, 3.0)
    mv_b = MultiVec(4.0, 6.0)
    for _ in range(1500):
        p1 = mv_a * mv_b
        p2 = mv_a * 2.5
        p3 = mv_a * 3
        d1 = mv_b / mv_a
        d2 = mv_b / 2.0
        pw = mv_a ** 2
        assert p1.x == 8.0 and p1.y == 18.0
        assert p2.x == 5.0 and p2.y == 7.5
        assert p3.x == 6.0 and p3.y == 9.0
        assert d1.x == 2.0 and d1.y == 2.0
        assert d2.x == 2.0 and d2.y == 3.0
        assert pw.x == 4.0 and pw.y == 9.0
    try:
        _ = mv_a / 0.0
    except ZeroDivisionError:
        pass
    else:
        raise AssertionError("Expected ZeroDivisionError for MultiVec / 0.0")
    alias_v = MultiVec(1.0, 1.5)
    for _ in range(10):
        alias_v += alias_v
    alias_v /= 4.0
    assert alias_v.x == 256.0 and alias_v.y == 384.0
    print("  [PASS] 5. Multi-branch isinstance(other, (int, float)), /, /=, **, & self-aliasing (v += v)")

    # 6. Complex number edge cases (ZeroDivisionError, aliasing, mixed float/complex)
    z = 1.0 + 2.0j
    for _ in range(1500):
        z = (z * (0.5 - 0.5j) + 1.5) - (0.25 + 0.25j)
        z = z / 1.0
        z = 2.0 * z - z * 1.0
    for zero_divisor in (0.0j, 0.0):
        try:
            _ = z / zero_divisor
        except ZeroDivisionError:
            pass
        else:
            raise AssertionError(f"Expected ZeroDivisionError for z / {zero_divisor!r}")
    try:
        _ = 1.0 / 0.0j
    except ZeroDivisionError:
        pass
    else:
        raise AssertionError("Expected ZeroDivisionError for 1.0 / 0.0j")
    print("  [PASS] 6. Complex arithmetic in-place reuse & ZeroDivisionError edge cases")

    # 7. Native buffer bounds, negative indexing, readonly, and released memoryview errors
    arr_d = array.array("d", [1.0, 2.0, 3.0, 4.0])
    mv_1d = memoryview(arr_d)
    for i in range(1500):
        idx = i & 3
        mv_1d[idx] = mv_1d[idx] + 0.5
        arr_d[idx] = arr_d[idx] - 0.5
    assert list(arr_d) == [1.0, 2.0, 3.0, 4.0]
    assert mv_1d[-1] == 4.0 and arr_d[-1] == 4.0

    # Out-of-bounds IndexError on 1D & 2D memoryview and array.array
    for container in (mv_1d, arr_d):
        for oob in (4, -5, 100):
            try:
                _ = container[oob]
            except IndexError:
                pass
            else:
                raise AssertionError(f"Expected IndexError on {type(container).__name__}[{oob}]")
            try:
                container[oob] = 1.0
            except IndexError:
                pass
            else:
                raise AssertionError(f"Expected IndexError on {type(container).__name__}[{oob}] = 1.0")

    # 2D memoryview indexing, negative indices, and out-of-bounds
    raw_2d = array.array("d", [float(i) for i in range(16)])
    mv_2d = memoryview(raw_2d).cast("B").cast("d", (4, 4))
    for _ in range(1500):
        mv_2d[1, 2] = mv_2d[0, 1] + mv_2d[-1, -1]
    assert mv_2d[1, 2] == 1.0 + 15.0
    for r_oob, c_oob in ((4, 0), (0, 4), (-5, 0), (0, -5)):
        try:
            _ = mv_2d[r_oob, c_oob]
        except IndexError:
            pass
        else:
            raise AssertionError(f"Expected IndexError on mv_2d[{r_oob}, {c_oob}]")

    # Readonly memoryview store must raise TypeError
    ro_mv = memoryview(b"\x01\x02\x03\x04")
    for _ in range(1500):
        assert ro_mv[2] == 3
    try:
        ro_mv[0] = 9
    except TypeError:
        pass
    else:
        raise AssertionError("Expected TypeError when writing to readonly memoryview")

    # Released memoryview mid-loop must raise ValueError
    temp_mv = memoryview(bytearray(b"\x10\x20\x30\x40"))
    caught_released = False
    for step in range(1500):
        if step == 1200:
            temp_mv.release()
        try:
            _ = temp_mv[0]
        except ValueError:
            caught_released = (step == 1200)
            break
    assert caught_released, "Released memoryview did not raise ValueError on step 1200"
    print("  [PASS] 7. Native buffer (memoryview 1D/2D, array.array, bytes/bytearray) bounds/readonly/release safety")
    print("=" * 78)


# ============================================================================
# Part 2: Math & Data-Science Benchmarks
# ============================================================================

# Baseline classes use a vararg `*_` parameter so `BINARY_OP` stays on the
# unspecialized C-slot `PyNumber_*` -> `slot_nb_*` path while executing the
# exact same Python operations inside the dunder body.

class Vec3Base:
    __slots__ = ("x", "y", "z")
    def __init__(self, x, y, z):
        self.x = x
        self.y = y
        self.z = z
    def __add__(self, other, *_):
        return Vec3Base(self.x + other.x, self.y + other.y, self.z + other.z)
    def __sub__(self, other, *_):
        return Vec3Base(self.x - other.x, self.y - other.y, self.z - other.z)
    def __mul__(self, other, *_):
        return Vec3Base(self.x * other, self.y * other, self.z * other)


class Vec3Fast:
    __slots__ = ("x", "y", "z")
    def __init__(self, x, y, z):
        self.x = x
        self.y = y
        self.z = z
    def __add__(self, other):
        return Vec3Fast(self.x + other.x, self.y + other.y, self.z + other.z)
    def __sub__(self, other):
        return Vec3Fast(self.x - other.x, self.y - other.y, self.z - other.z)
    def __mul__(self, other):
        return Vec3Fast(self.x * other, self.y * other, self.z * other)


@strict_struct
class Vec3Struct:
    x: float
    y: float
    z: float
    def __init__(self, x: float, y: float, z: float):
        self.x = x
        self.y = y
        self.z = z
    def __add__(self, other):
        return Vec3Struct(self.x + other.x, self.y + other.y, self.z + other.z)
    def __sub__(self, other):
        return Vec3Struct(self.x - other.x, self.y - other.y, self.z - other.z)
    def __mul__(self, other: float):
        return Vec3Struct(self.x * other, self.y * other, self.z * other)


class DualBase:
    __slots__ = ("val", "der")
    def __init__(self, val, der):
        self.val = val
        self.der = der
    def __add__(self, other, *_):
        return DualBase(self.val + other.val, self.der + other.der)
    def __sub__(self, other, *_):
        return DualBase(self.val - other.val, self.der - other.der)
    def __mul__(self, other, *_):
        return DualBase(self.val * other.val, self.val * other.der + self.der * other.val)


class DualFast:
    __slots__ = ("val", "der")
    def __init__(self, val, der):
        self.val = val
        self.der = der
    def __add__(self, other):
        if not isinstance(other, DualFast):
            return NotImplemented
        return DualFast(self.val + other.val, self.der + other.der)
    def __sub__(self, other):
        if not isinstance(other, DualFast):
            return NotImplemented
        return DualFast(self.val - other.val, self.der - other.der)
    def __mul__(self, other):
        if not isinstance(other, DualFast):
            return NotImplemented
        return DualFast(self.val * other.val, self.val * other.der + self.der * other.val)


class Mat2Base:
    __slots__ = ("a", "b", "c", "d")
    def __init__(self, a, b, c, d):
        self.a = a
        self.b = b
        self.c = c
        self.d = d
    def __matmul__(self, other, *_):
        return Mat2Base(
            self.a * other.a + self.b * other.c,
            self.a * other.b + self.b * other.d,
            self.c * other.a + self.d * other.c,
            self.c * other.b + self.d * other.d,
        )


class Mat2Fast:
    __slots__ = ("a", "b", "c", "d")
    def __init__(self, a, b, c, d):
        self.a = a
        self.b = b
        self.c = c
        self.d = d
    def __matmul__(self, other):
        if not isinstance(other, Mat2Fast):
            return NotImplemented
        return Mat2Fast(
            self.a * other.a + self.b * other.c,
            self.a * other.b + self.b * other.d,
            self.c * other.a + self.d * other.c,
            self.c * other.b + self.d * other.d,
        )


def bench_vec3_base(n):
    p = Vec3Base(1.0, 2.0, 3.0)
    v = Vec3Base(0.1, 0.2, 0.3)
    f = Vec3Base(0.01, -0.02, 0.03)
    dt = 0.5
    for _ in range(n):
        v = (v + f) * dt
        p = p + v - f
    return p.x + p.y + p.z


def bench_vec3_fast(n):
    p = Vec3Fast(1.0, 2.0, 3.0)
    v = Vec3Fast(0.1, 0.2, 0.3)
    f = Vec3Fast(0.01, -0.02, 0.03)
    dt = 0.5
    for _ in range(n):
        v = (v + f) * dt
        p = p + v - f
    return p.x + p.y + p.z


def bench_vec3_struct(n):
    p = Vec3Struct(1.0, 2.0, 3.0)
    v = Vec3Struct(0.1, 0.2, 0.3)
    f = Vec3Struct(0.01, -0.02, 0.03)
    dt = 0.5
    for _ in range(n):
        v = (v + f) * dt
        p = p + v - f
    return p.x + p.y + p.z


def bench_autodiff_base(n):
    x = DualBase(1.5, 1.0)
    c1 = DualBase(0.9999, 0.0)
    c2 = DualBase(0.0001, 0.0)
    for _ in range(n):
        x = x * c1 + (x - c2) * c2
    return x.val + x.der


def bench_autodiff_fast(n):
    x = DualFast(1.5, 1.0)
    c1 = DualFast(0.9999, 0.0)
    c2 = DualFast(0.0001, 0.0)
    for _ in range(n):
        x = x * c1 + (x - c2) * c2
    return x.val + x.der


def bench_matmul_base(n):
    m = Mat2Base(1.0, 0.0001, -0.0001, 1.0)
    rot = Mat2Base(0.9999995, -0.001, 0.001, 0.9999995)
    for _ in range(n):
        m = m @ rot
    return m.a + m.d


def bench_matmul_fast(n):
    m = Mat2Fast(1.0, 0.0001, -0.0001, 1.0)
    rot = Mat2Fast(0.9999995, -0.001, 0.001, 0.9999995)
    for _ in range(n):
        m = m @ rot
    return m.a + m.d


def bench_complex_cslot(n):
    c_mul = complex.__mul__
    c_add = complex.__add__
    c_sub = complex.__sub__
    z = 0.1 + 0.2j
    c = -0.4 + 0.6j
    scale = 0.5 + 0.0j
    for _ in range(n):
        z = c_sub(c_add(c_mul(z, scale), c), c)
    return z.real + z.imag


def bench_complex_fast(n):
    z = 0.1 + 0.2j
    c = -0.4 + 0.6j
    scale = 0.5 + 0.0j
    for _ in range(n):
        z = (z * scale + c) - c
    return z.real + z.imag


def bench_mv1d_cslot(mv_x, mv_y, n):
    getitem = memoryview.__getitem__
    setitem = memoryview.__setitem__
    a = 0.999
    for _ in range(n):
        for i in range(64):
            setitem(mv_y, i, a * getitem(mv_x, i) + getitem(mv_y, i))
    return getitem(mv_y, 0)


def bench_mv1d_fast(mv_x, mv_y, n):
    a = 0.999
    for _ in range(n):
        for i in range(64):
            mv_y[i] = a * mv_x[i] + mv_y[i]
    return mv_y[0]


def bench_array_cslot(arr_x, arr_y, n):
    getitem = type(arr_x).__getitem__
    setitem = type(arr_x).__setitem__
    a = 0.999
    for _ in range(n):
        for i in range(64):
            setitem(arr_y, i, a * getitem(arr_x, i) + getitem(arr_y, i))
    return getitem(arr_y, 0)


def bench_array_fast(arr_x, arr_y, n):
    a = 0.999
    for _ in range(n):
        for i in range(64):
            arr_y[i] = a * arr_x[i] + arr_y[i]
    return arr_y[0]


def bench_mv2d_cslot(mv_grid, mv_out, n):
    getitem = memoryview.__getitem__
    setitem = memoryview.__setitem__
    w = 0.25
    for _ in range(n):
        for r in range(1, 7):
            for c in range(1, 7):
                val = w * (
                    getitem(mv_grid, (r - 1, c))
                    + getitem(mv_grid, (r + 1, c))
                    + getitem(mv_grid, (r, c - 1))
                    + getitem(mv_grid, (r, c + 1))
                )
                setitem(mv_out, (r, c), val)
    return getitem(mv_out, (3, 3))


def bench_mv2d_fast(mv_grid, mv_out, n):
    w = 0.25
    for _ in range(n):
        for r in range(1, 7):
            for c in range(1, 7):
                mv_out[r, c] = w * (
                    mv_grid[r - 1, c]
                    + mv_grid[r + 1, c]
                    + mv_grid[r, c - 1]
                    + mv_grid[r, c + 1]
                )
    return mv_out[3, 3]


def time_fn(fn, *args, repeats=5):
    fn(*args)  # warmup
    best = float("inf")
    for _ in range(repeats):
        t0 = time.perf_counter()
        fn(*args)
        dt = time.perf_counter() - t0
        if dt < best:
            best = dt
    return best


def run_benchmarks():
    N = 100_000
    N_BUF = 3_000
    N_2D = 4_000

    x_buf1 = array.array("d", [float(i) * 0.01 for i in range(64)])
    y_buf1 = array.array("d", [1.0 for _ in range(64)])
    y_buf2 = array.array("d", [1.0 for _ in range(64)])
    mv_x = memoryview(x_buf1)
    mv_y1 = memoryview(y_buf1)
    mv_y2 = memoryview(y_buf2)

    arr_x = array.array("d", [float(i) * 0.01 for i in range(64)])
    arr_y1 = array.array("d", [1.0 for _ in range(64)])
    arr_y2 = array.array("d", [1.0 for _ in range(64)])

    grid_raw = array.array("d", [float(i) * 0.1 for i in range(64)])
    out_raw1 = array.array("d", [0.0 for _ in range(64)])
    out_raw2 = array.array("d", [0.0 for _ in range(64)])
    mv_grid = memoryview(grid_raw).cast("B").cast("d", (8, 8))
    mv_out1 = memoryview(out_raw1).cast("B").cast("d", (8, 8))
    mv_out2 = memoryview(out_raw2).cast("B").cast("d", (8, 8))

    cases = [
        ("1. Vec3 Physics (+, -, *)", lambda: bench_vec3_base(N), lambda: bench_vec3_fast(N)),
        ("2. Vec3 @struct (+, -, *)", lambda: bench_vec3_base(N), lambda: bench_vec3_struct(N)),
        ("3. Dual Autodiff (+, -, *)", lambda: bench_autodiff_base(N), lambda: bench_autodiff_fast(N)),
        ("4. Mat2 @ Matrix Multiply", lambda: bench_matmul_base(N), lambda: bench_matmul_fast(N)),
        ("5. Complex Signal Kernel", lambda: bench_complex_cslot(N), lambda: bench_complex_fast(N)),
        ("6. 1D memoryview('d') SAXPY", lambda: bench_mv1d_cslot(mv_x, mv_y1, N_BUF), lambda: bench_mv1d_fast(mv_x, mv_y2, N_BUF)),
        ("7. 1D array.array('d') SAXPY", lambda: bench_array_cslot(arr_x, arr_y1, N_BUF), lambda: bench_array_fast(arr_x, arr_y2, N_BUF)),
        ("8. 2D memoryview[r, c] Stencil", lambda: bench_mv2d_cslot(mv_grid, mv_out1, N_2D), lambda: bench_mv2d_fast(mv_grid, mv_out2, N_2D)),
    ]

    print(f"{'Workload':<32} | {'C-Slot (ms)':>12} | {'Specialized (ms)':>16} | {'Speedup':>9}")
    print("-" * 78)
    prod = 1.0
    for name, base_fn, fast_fn in cases:
        t_base = time_fn(base_fn) * 1000.0
        t_fast = time_fn(fast_fn) * 1000.0
        sp = t_base / t_fast
        prod *= sp
        print(f"{name:<32} | {t_base:>12.2f} | {t_fast:>16.2f} | {sp:>8.2f}x")
    geomean = prod ** (1.0 / len(cases))
    print("-" * 78)
    print(f"{'Geometric Mean Speedup':<32} | {'':>12} | {'':>16} | {geomean:>8.2f}x")
    print("=" * 78)


if __name__ == "__main__":
    run_adversarial_safety_tests()
    run_benchmarks()
