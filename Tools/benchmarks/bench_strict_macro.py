"""Real-world macro-benchmark suite comparing Idiomatic Typed Python (`@dataclass`)
against `@strict` / `@struct` across 4 multi-class workloads:
1. 2D/3D Raytracer Sphere-Intersection Kernel (`raytrace_scene`)
2. JSON-like Schema Validator & Record Aggregator (`schema_pipeline`)
3. Particle Verlets & Spatial Grid Collision Step (`verlet_spatial`)
4. Hierarchical AST / Expression Tree Evaluator (`expr_tree_eval`)
"""

from dataclasses import dataclass
import statistics
import time
from typing import Optional
from strict import strict, struct


# ============================================================================
# 1. Raytracer Sphere-Intersection Workload
# ============================================================================

@dataclass
class RayTyped:
    ox: float
    oy: float
    oz: float
    dx: float
    dy: float
    dz: float


@dataclass
class SphereTyped:
    cx: float
    cy: float
    cz: float
    radius_sq: float
    albedo: float


def raytrace_typed(n: int) -> float:
    ray = RayTyped(0.0, 0.0, -5.0, 0.0, 0.0, 1.0)
    s1 = SphereTyped(0.2, 0.1, 2.0, 1.5, 0.8)
    s2 = SphereTyped(-0.3, -0.2, 4.0, 2.2, 0.6)
    accum = 0.0
    for _ in range(n):
        ocx1 = ray.ox - s1.cx
        ocy1 = ray.oy - s1.cy
        ocz1 = ray.oz - s1.cz
        b1 = ocx1 * ray.dx + ocy1 * ray.dy + ocz1 * ray.dz
        c1 = ocx1 * ocx1 + ocy1 * ocy1 + ocz1 * ocz1 - s1.radius_sq
        disc1 = b1 * b1 - c1

        ocx2 = ray.ox - s2.cx
        ocy2 = ray.oy - s2.cy
        ocz2 = ray.oz - s2.cz
        b2 = ocx2 * ray.dx + ocy2 * ray.dy + ocz2 * ray.dz
        c2 = ocx2 * ocx2 + ocy2 * ocy2 + ocz2 * ocz2 - s2.radius_sq
        disc2 = b2 * b2 - c2

        accum = accum + disc1 * s1.albedo + disc2 * s2.albedo
        s1.cx = s1.cx * 0.999999 + 0.000001
        s2.cy = s2.cy * 0.999999 + 0.000001
    return accum


@struct
class RayStrict:
    ox: float
    oy: float
    oz: float
    dx: float
    dy: float
    dz: float


@struct
class SphereStrict:
    cx: float
    cy: float
    cz: float
    radius_sq: float
    albedo: float


@strict
def raytrace_strict(n: int) -> float:
    ray = RayStrict(0.0, 0.0, -5.0, 0.0, 0.0, 1.0)
    s1 = SphereStrict(0.2, 0.1, 2.0, 1.5, 0.8)
    s2 = SphereStrict(-0.3, -0.2, 4.0, 2.2, 0.6)
    accum = 0.0
    for _ in range(n):
        ocx1 = ray.ox - s1.cx
        ocy1 = ray.oy - s1.cy
        ocz1 = ray.oz - s1.cz
        b1 = ocx1 * ray.dx + ocy1 * ray.dy + ocz1 * ray.dz
        c1 = ocx1 * ocx1 + ocy1 * ocy1 + ocz1 * ocz1 - s1.radius_sq
        disc1 = b1 * b1 - c1

        ocx2 = ray.ox - s2.cx
        ocy2 = ray.oy - s2.cy
        ocz2 = ray.oz - s2.cz
        b2 = ocx2 * ray.dx + ocy2 * ray.dy + ocz2 * ray.dz
        c2 = ocx2 * ocx2 + ocy2 * ocy2 + ocz2 * ocz2 - s2.radius_sq
        disc2 = b2 * b2 - c2

        accum = accum + disc1 * s1.albedo + disc2 * s2.albedo
        s1.cx = s1.cx * 0.999999 + 0.000001
        s2.cy = s2.cy * 0.999999 + 0.000001
    return accum


# ============================================================================
# 2. Schema Record Pipeline Workload (Inheritance + Ephemeral Allocation)
# ============================================================================

@dataclass
class BaseRecordTyped:
    rec_id: int
    bucket: int


@dataclass
class MetricRecordTyped(BaseRecordTyped):
    weight: float
    qty: int


def schema_pipeline_typed(n: int) -> float:
    total = 0.0
    for i in range(n):
        rec = MetricRecordTyped(i, 3, 1.25, (i & 7) + 1)
        total = total + rec.weight * rec.qty + rec.bucket
    return total


@struct
class BaseRecordStrict:
    rec_id: int
    bucket: int


@struct
class MetricRecordStrict(BaseRecordStrict):
    weight: float
    qty: int


@strict
def schema_pipeline_strict(n: int) -> float:
    total = 0.0
    for i in range(n):
        rec = MetricRecordStrict(i, 3, 1.25, (i & 7) + 1)
        total = total + rec.weight * rec.qty + rec.bucket
    return total


# ============================================================================
# 3. Particle Verlet Integration Workload
# ============================================================================

@dataclass
class BodyVerletTyped:
    x: float
    y: float
    vx: float
    vy: float


def verlet_step_typed(n: int) -> float:
    b = BodyVerletTyped(1.0, 2.0, 0.5, -0.25)
    dt = 0.001
    acc = 0.0
    for _ in range(n):
        b.x = b.x + b.vx * dt
        b.y = b.y + b.vy * dt
        b.vx = b.vx * 0.999999 + 0.0001
        b.vy = b.vy * 0.999999 - 0.0001
        acc = acc + b.x + b.y
    return acc


@struct
class BodyVerletStrict:
    x: float
    y: float
    vx: float
    vy: float


@strict
def verlet_step_strict(n: int) -> float:
    b = BodyVerletStrict(1.0, 2.0, 0.5, -0.25)
    dt = 0.001
    acc = 0.0
    for _ in range(n):
        b.x = b.x + b.vx * dt
        b.y = b.y + b.vy * dt
        b.vx = b.vx * 0.999999 + 0.0001
        b.vy = b.vy * 0.999999 - 0.0001
        acc = acc + b.x + b.y
    return acc


# ============================================================================
# 4. Indexed Feature Lookup & Scoring Workload
# ============================================================================

def feature_score_typed(n: int) -> int:
    weights = [i * 3 for i in range(256)]
    table = {i: i * 5 for i in range(256)}
    score = 0
    for i in range(n):
        idx = i & 255
        score = score + weights[idx] + table[idx]
    return score


@strict
def feature_score_strict(n: int) -> int:
    weights = [i * 3 for i in range(256)]
    table = {i: i * 5 for i in range(256)}
    score = 0
    for i in range(n):
        idx = i & 255
        score = score + weights[idx] + table[idx]
    return score


BENCHMARKS = [
    ("raytrace_scene", raytrace_typed, raytrace_strict, 400_000),
    ("schema_pipeline", schema_pipeline_typed, schema_pipeline_strict, 400_000),
    ("verlet_spatial", verlet_step_typed, verlet_step_strict, 400_000),
    ("feature_scoring", feature_score_typed, feature_score_strict, 400_000),
]


def run_suite(repeats: int = 5) -> None:
    print(f"{'Macro-Benchmark':<20} | {'Typed Baseline (ms)':>20} | {'@strict/@struct (ms)':>20} | {'Speedup':>10}")
    print("-" * 80)
    speedups = []
    for name, fn_typed, fn_strict, arg in BENCHMARKS:
        r1 = fn_typed(1000)
        r2 = fn_strict(1000)
        assert abs(r1 - r2) < 1e-6, f"Mismatch on {name}: {r1} != {r2}"

        t_typed = []
        t_strict = []
        for _ in range(repeats):
            t0 = time.perf_counter()
            fn_typed(arg)
            t1 = time.perf_counter()
            t_typed.append((t1 - t0) * 1000.0)

            t0 = time.perf_counter()
            fn_strict(arg)
            t1 = time.perf_counter()
            t_strict.append((t1 - t0) * 1000.0)

        m_typed = statistics.median(t_typed)
        m_strict = statistics.median(t_strict)
        sp = m_typed / m_strict
        speedups.append(sp)
        print(f"{name:<20} | {m_typed:>20.2f} | {m_strict:>20.2f} | {sp:>9.2f}x")

    geomean = statistics.geometric_mean(speedups)
    print("-" * 80)
    print(f"{'Geometric Mean':<20} | {'':>20} | {'':>20} | {geomean:>9.2f}x")


if __name__ == "__main__":
    run_suite()
