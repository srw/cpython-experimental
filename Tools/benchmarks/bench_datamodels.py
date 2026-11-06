"""
Benchmark & Adversarial Safety Suite for Ecosystem #2:
Data Models, Validation & Schemas (dataclasses & attrs).
"""

import dataclasses
from dataclasses import dataclass, asdict as dc_asdict, astuple as dc_astuple, replace as dc_replace
import math
import os
import statistics
import sys
import time

try:
    import attrs
    from attrs import define, frozen, asdict as attr_asdict, astuple as attr_astuple, evolve as attr_evolve
    HAS_ATTRS = True
except ImportError:
    HAS_ATTRS = False


# ---------------------------------------------------------------------------
# Model Definitions
# ---------------------------------------------------------------------------

@dataclass(order=True)
class DC:
    a: int
    b: int
    c: str


@dataclass(order=True)
class DCDef:
    a: int
    b: int = 20
    c: str = "hello"


@dataclass(slots=True, order=True)
class DCSlots:
    a: int
    b: int
    c: str


@dataclass(frozen=True, order=True)
class DCFrozen:
    a: int
    b: int
    c: str


@dataclass(unsafe_hash=True, order=True)
class DCUnsafeHash:
    a: int
    b: int
    c: str


if HAS_ATTRS:
    @define(order=True)
    class AttrSlots:
        a: int
        b: int
        c: str

    @define(slots=False, order=True)
    class AttrDict:
        a: int
        b: int = 20
        c: str = "hello"

    @frozen(order=True)
    class AttrFrozen:
        a: int
        b: int
        c: str


# ---------------------------------------------------------------------------
# Adversarial Semantic & Deopt Safety Suite
# ---------------------------------------------------------------------------

def run_safety_tests():
    print("Running adversarial semantic & deopt safety tests...")

    # 1. Basic instantiation, defaults, kwargs
    for opt in (False, True):
        sys._set_datamodel_opt(opt)
        for _ in range(150):
            d1 = DC(1, 2, "x")
            d2 = DCDef(1)
            d3 = DC(a=1, b=2, c="x")
            d4 = DCSlots(1, 2, "x")
            d5 = DCFrozen(1, 2, "x")
        assert (d1.a, d1.b, d1.c) == (1, 2, "x")
        assert (d2.a, d2.b, d2.c) == (1, 20, "hello")
        assert d1 == d3
        assert (d4.a, d4.b, d4.c) == (1, 2, "x")
        assert (d5.a, d5.b, d5.c) == (1, 2, "x")

    # 2. NaN reflexivity semantics:
    # dataclasses generates `if self is other: return True`, whereas attrs does not.
    sys._set_datamodel_opt(True)
    nan = float("nan")
    for _ in range(150):
        dc_nan1 = DC(1, 2, nan)  # type: ignore
        dc_nan2 = DC(1, 2, nan)  # type: ignore
        assert (dc_nan1 == dc_nan1) is True
        assert (dc_nan1 != dc_nan1) is False
        assert (dc_nan1 == dc_nan2) is False
        assert (dc_nan1 != dc_nan2) is True

    if HAS_ATTRS:
        for _ in range(150):
            at_nan1 = AttrSlots(1, 2, nan)  # type: ignore
            at_nan2 = AttrSlots(1, 2, nan)  # type: ignore
            assert (at_nan1 == at_nan1) is False
            assert (at_nan1 != at_nan1) is True
            assert (at_nan1 == at_nan2) is False

    # 3. Exact hash equivalence between baseline and optimized
    for cls in ([DCFrozen, DCUnsafeHash] + ([AttrFrozen] if HAS_ATTRS else [])):
        sys._set_datamodel_opt(False)
        obj_base = cls(42, -99, "cpython")
        h_base = [hash(obj_base) for _ in range(100)][-1]

        sys._set_datamodel_opt(True)
        obj_opt = cls(42, -99, "cpython")
        h_opt = [hash(obj_opt) for _ in range(100)][-1]
        assert h_base == h_opt, f"Hash mismatch for {cls}: {h_base} != {h_opt}"

    # 4. Ordering & Subclass isolation
    class DCSub(DC):
        pass

    sys._set_datamodel_opt(True)
    for _ in range(150):
        base_inst = DC(1, 2, "a")
        base_inst2 = DC(1, 3, "a")
        sub_inst = DCSub(1, 2, "a")
        assert base_inst < base_inst2
        assert base_inst <= base_inst2
        assert base_inst2 > base_inst
        assert base_inst2 >= base_inst
        assert not (base_inst == sub_inst)
        assert base_inst != sub_inst

    # 5. Monkey-patching __eq__, __lt__, __hash__ after warmup
    @dataclass(frozen=True, order=True)
    class Patchable:
        x: int
        y: int

    p1 = Patchable(1, 2)
    p2 = Patchable(1, 3)
    for _ in range(150):
        assert p1 != p2
        assert p1 < p2
        _ = hash(p1)

    Patchable.__eq__ = lambda self, other: True  # type: ignore
    assert p1 == p2, "Monkey-patched __eq__ was not respected!"

    Patchable.__lt__ = lambda self, other: False  # type: ignore
    assert not (p1 < p2), "Monkey-patched __lt__ was not respected!"

    Patchable.__hash__ = lambda self: 1234567  # type: ignore
    assert hash(p1) == 1234567, "Monkey-patched __hash__ was not respected!"

    # 6. Deleted attribute & extra attribute semantics
    @dataclass(order=True)
    class MutableDC:
        a: int
        b: int

    m1 = MutableDC(1, 2)
    m2 = MutableDC(1, 2)
    for _ in range(150):
        assert m1 == m2
        assert dc_asdict(m1) == {"a": 1, "b": 2}
        assert dc_astuple(m1) == (1, 2)
        assert dc_replace(m1, b=9) == MutableDC(1, 9)

    del m1.a
    for fn in (
        lambda: m1 == m2,
        lambda: m1 < m2,
        lambda: dc_asdict(m1),
        lambda: dc_astuple(m1),
        lambda: dc_replace(m1, b=5),
    ):
        try:
            fn()
            raise AssertionError("Expected AttributeError on deleted attribute")
        except AttributeError:
            pass

    # 7. Nested dataclasses & mutable containers in asdict / astuple
    @dataclass
    class Inner:
        x: int

    @dataclass
    class Outer:
        inner: Inner
        items: list

    o = Outer(Inner(10), [1, 2, 3])
    for _ in range(150):
        d = dc_asdict(o)
        t = dc_astuple(o)
        assert d == {"inner": {"x": 10}, "items": [1, 2, 3]}
        assert d["items"] is not o.items
        assert t == ((10,), [1, 2, 3])
        assert t[1] is not o.items

    # Custom dict_factory / tuple_factory
    from collections import OrderedDict
    for _ in range(150):
        od = dc_asdict(DC(1, 2, "z"), dict_factory=OrderedDict)
        assert type(od) is OrderedDict
        lt = dc_astuple(DC(1, 2, "z"), tuple_factory=list)
        assert type(lt) is list and lt == [1, 2, "z"]

    # 8. Frozen mutation error
    f_dc = DCFrozen(1, 2, "x")
    try:
        f_dc.a = 99  # type: ignore
        raise AssertionError("Expected FrozenInstanceError")
    except dataclasses.FrozenInstanceError:
        pass

    if HAS_ATTRS:
        for _ in range(150):
            a_s = AttrSlots(1, 2, "x")
            a_d = AttrDict(1)
            a_f = AttrFrozen(1, 2, "x")
            assert attr_asdict(a_s) == {"a": 1, "b": 2, "c": "x"}
            assert attr_astuple(a_s) == (1, 2, "x")
            assert attr_evolve(a_s, b=42) == AttrSlots(1, 42, "x")
            assert attr_evolve(a_f, c="y") == AttrFrozen(1, 2, "y")
            assert (a_d.a, a_d.b, a_d.c) == (1, 20, "hello")

        try:
            a_f.a = 99  # type: ignore
            raise AssertionError("Expected FrozenInstanceError for attrs.frozen")
        except Exception:
            pass

    print("All adversarial safety tests PASSED!")


# ---------------------------------------------------------------------------
# A/B Microbenchmark Suite
# ---------------------------------------------------------------------------

def bench(fn, iters=200_000, repeats=5):
    # Warmup
    fn(2000)
    times = []
    for _ in range(repeats):
        t0 = time.perf_counter()
        fn(iters)
        t1 = time.perf_counter()
        times.append(t1 - t0)
    return statistics.median(times)


def w_dc_init_pos(n):
    cls = DC
    for _ in range(n):
        cls(1, 2, "abc")
        cls(3, 4, "def")


def w_dc_init_def(n):
    cls = DCDef
    for _ in range(n):
        cls(1)
        cls(2)


def w_dc_init_kw(n):
    cls = DC
    for _ in range(n):
        cls(a=1, b=2, c="abc")
        cls(a=3, b=4, c="def")


def w_dc_slots_init(n):
    cls = DCSlots
    for _ in range(n):
        cls(1, 2, "abc")
        cls(3, 4, "def")


def w_dc_frozen_init(n):
    cls = DCFrozen
    for _ in range(n):
        cls(1, 2, "abc")
        cls(3, 4, "def")


def w_dc_eq_order(n):
    x1 = DC(1, 2, "abc")
    x2 = DC(1, 2, "abc")
    x3 = DC(1, 3, "abc")
    for _ in range(n):
        _ = (x1 == x2) and (x1 != x3) and (x1 < x3) and (x3 > x1)


def w_dc_hash(n):
    x1 = DCFrozen(1, 2, "abc")
    x2 = DCFrozen(3, 4, "def")
    h = hash
    for _ in range(n):
        h(x1)
        h(x2)


def w_dc_asdict_astuple_replace(n):
    x = DC(1, 2, "abc")
    f_dict = dc_asdict
    f_tup = dc_astuple
    f_rep = dc_replace
    for _ in range(n):
        f_dict(x)
        f_tup(x)
        f_rep(x, b=99)


if HAS_ATTRS:
    def w_attr_slots_init(n):
        cls = AttrSlots
        for _ in range(n):
            cls(1, 2, "abc")
            cls(3, 4, "def")

    def w_attr_dict_init(n):
        cls = AttrDict
        for _ in range(n):
            cls(1)
            cls(2, 3, "xyz")

    def w_attr_frozen_init(n):
        cls = AttrFrozen
        for _ in range(n):
            cls(1, 2, "abc")
            cls(3, 4, "def")

    def w_attr_eq_order(n):
        x1 = AttrSlots(1, 2, "abc")
        x2 = AttrSlots(1, 2, "abc")
        x3 = AttrSlots(1, 3, "abc")
        for _ in range(n):
            _ = (x1 == x2) and (x1 != x3) and (x1 < x3) and (x3 > x1)

    def w_attr_hash(n):
        x1 = AttrFrozen(1, 2, "abc")
        x2 = AttrFrozen(3, 4, "def")
        h = hash
        for _ in range(n):
            h(x1)
            h(x2)

    def w_attr_asdict_astuple_evolve(n):
        x = AttrSlots(1, 2, "abc")
        f_dict = attr_asdict
        f_tup = attr_astuple
        f_ev = attr_evolve
        for _ in range(n):
            f_dict(x)
            f_tup(x)
            f_ev(x, b=99)


def run_benchmarks():
    jit_status = os.environ.get("PYTHON_JIT", "0")
    print(f"\n=== Ecosystem #2 Benchmarks (PYTHON_JIT={jit_status}) ===")
    workloads = [
        ("dataclass init (positional)", w_dc_init_pos, 200_000),
        ("dataclass init (defaults)", w_dc_init_def, 200_000),
        ("dataclass init (kwargs)", w_dc_init_kw, 200_000),
        ("dataclass(slots=True) init", w_dc_slots_init, 200_000),
        ("dataclass(frozen=True) init", w_dc_frozen_init, 200_000),
        ("dataclass == / != / < / >", w_dc_eq_order, 200_000),
        ("dataclass(frozen=True) hash()", w_dc_hash, 200_000),
        ("dataclasses asdict/astuple/replace", w_dc_asdict_astuple_replace, 100_000),
    ]
    if HAS_ATTRS:
        workloads.extend([
            ("attrs.define (slots) init", w_attr_slots_init, 200_000),
            ("attrs.define(slots=False) init", w_attr_dict_init, 200_000),
            ("attrs.frozen init", w_attr_frozen_init, 200_000),
            ("attrs.define == / != / < / >", w_attr_eq_order, 200_000),
            ("attrs.frozen hash()", w_attr_hash, 200_000),
            ("attrs asdict/astuple/evolve", w_attr_asdict_astuple_evolve, 100_000),
        ])

    print(f"{'Workload':<36} | {'Base (ms)':>10} | {'Opt (ms)':>10} | {'Speedup':>9}")
    print("-" * 74)
    speedups = []
    for name, fn, iters in workloads:
        sys._set_datamodel_opt(False)
        t_base = bench(fn, iters=iters) * 1000.0
        sys._set_datamodel_opt(True)
        t_opt = bench(fn, iters=iters) * 1000.0
        sp = t_base / t_opt
        speedups.append(sp)
        print(f"{name:<36} | {t_base:10.2f} | {t_opt:10.2f} | {sp:8.2f}x")
    geomean = math.exp(sum(math.log(s) for s in speedups) / len(speedups))
    print("-" * 74)
    print(f"{'Geometric Mean':<36} | {'':>10} | {'':>10} | {geomean:8.2f}x")


if __name__ == "__main__":
    run_safety_tests()
    run_benchmarks()
