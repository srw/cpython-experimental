"""
Benchmark & Adversarial Safety Suite for Pure-Python Graph Libraries (NetworkX 3.7).

Tests and benchmarks three layers of on-the-fly CPython optimizations:
  1. @functools.cached_property / materialized-dict LOAD_ATTR specialization
     (G.adj, G.nodes, G.edges -> LOAD_ATTR_WITH_HINT).
  2. Zero-frame inline proxy __getitem__ and __iter__ specialization with
     1-slot wrapper recycling (AtlasView, AdjacencyView, Graph[u][v], for v in G[u]).
  3. C-level graph algorithm loop fusion (BFS connected components, unweighted
     shortest path lengths, binary-heap Dijkstra, CSR PageRank power iteration,
     and forward-star triangle counting).
"""

import math
import os
import statistics
import sys
import time

EXT_LIBS = "/Users/srw/.gemini/antigravity/brain/c88a881c-4304-4ea5-8b0e-4fc31a1290c8/scratch/ext_libs"
if os.path.isdir(EXT_LIBS) and EXT_LIBS not in sys.path:
    sys.path.insert(0, EXT_LIBS)

import networkx as nx
from networkx.algorithms.link_analysis.pagerank_alg import _pagerank_python
from networkx.classes.coreviews import AtlasView, AdjacencyView


def build_benchmark_graph(n=800, m=6, seed=42):
    G = nx.barabasi_albert_graph(n, m, seed=seed)
    for u, v in G.edges():
        G[u][v]["weight"] = ((u * 31 + v * 17) % 100) / 10.0 + 0.1
    return G


def traverse_views_sum_weights(G):
    total = 0.0
    for u in G:
        nbrs = G[u]
        for v in nbrs:
            total += nbrs[v]["weight"]
    return total


def run_adversarial_safety_tests():
    print("=" * 78)
    print("1. ADVERSARIAL SAFETY & SEMANTIC EQUIVALENCE SUITE (NetworkX 3.7)")
    print("=" * 78)

    G = build_benchmark_graph(120, 4, seed=7)

    # 1. Exact parity between baseline (opt=False) and optimized (opt=True)
    sys._set_graph_opt(False)
    ref_view_sum = traverse_views_sum_weights(G)
    ref_cc = [set(c) for c in nx.connected_components(G)]
    ref_sssp = nx.single_source_shortest_path_length(G, 0)
    ref_sssp_cut = nx.single_source_shortest_path_length(G, 0, cutoff=2)
    ref_dijk_len = nx.single_source_dijkstra_path_length(G, 0)
    ref_dijk_path = nx.dijkstra_path(G, 0, 119)
    ref_pr = _pagerank_python(G, alpha=0.85, tol=1e-6, max_iter=100)
    ref_tri = nx.triangles(G)

    sys._set_graph_opt(True)
    for _ in range(5):
        opt_view_sum = traverse_views_sum_weights(G)
        opt_cc = [set(c) for c in nx.connected_components(G)]
        opt_sssp = nx.single_source_shortest_path_length(G, 0)
        opt_sssp_cut = nx.single_source_shortest_path_length(G, 0, cutoff=2)
        opt_dijk_len = nx.single_source_dijkstra_path_length(G, 0)
        opt_dijk_path = nx.dijkstra_path(G, 0, 119)
        opt_pr = _pagerank_python(G, alpha=0.85, tol=1e-6, max_iter=100)
        opt_tri = nx.triangles(G)

    assert math.isclose(ref_view_sum, opt_view_sum, rel_tol=0.0, abs_tol=1e-12), (
        f"View sum mismatch: {ref_view_sum} vs {opt_view_sum}"
    )
    assert ref_cc == opt_cc, "Connected components mismatch"
    assert ref_sssp == opt_sssp, "SSSP mismatch"
    assert ref_sssp_cut == opt_sssp_cut, "SSSP with cutoff=2 mismatch"
    assert ref_dijk_path == opt_dijk_path, "Dijkstra path mismatch"
    assert ref_dijk_len.keys() == opt_dijk_len.keys(), "Dijkstra keys mismatch"
    for k in ref_dijk_len:
        assert math.isclose(ref_dijk_len[k], opt_dijk_len[k], rel_tol=1e-12, abs_tol=1e-12), (
            f"Dijkstra dist mismatch at node {k}: {ref_dijk_len[k]} vs {opt_dijk_len[k]}"
        )
    assert ref_pr.keys() == opt_pr.keys(), "PageRank keys mismatch"
    for k in ref_pr:
        assert math.isclose(ref_pr[k], opt_pr[k], rel_tol=1e-12, abs_tol=1e-12), (
            f"PageRank score mismatch at node {k}: {ref_pr[k]} vs {opt_pr[k]}"
        )
    assert ref_tri == opt_tri, "Triangles count mismatch"
    print("  [PASS] Exact numerical & structural parity across all 6 algorithms")

    # 2. KeyError preservation on missing nodes / edges
    for bad_node in (-1, 999999, "missing"):
        try:
            _ = G[bad_node]
            raise AssertionError(f"Expected KeyError for G[{bad_node!r}]")
        except KeyError:
            pass
        try:
            _ = G[0][bad_node]
            raise AssertionError(f"Expected KeyError for G[0][{bad_node!r}]")
        except KeyError:
            pass
    print("  [PASS] KeyError raised identically on missing nodes and edges")

    # 3. Monkey-patching AtlasView.__getitem__ and AtlasView.__iter__ after warmup
    orig_gi = AtlasView.__getitem__
    try:
        AtlasView.__getitem__ = lambda self, k: {"weight": -42.0}
        patched_sum = traverse_views_sum_weights(G)
        expected_patched = -42.0 * (2 * G.number_of_edges())
        assert math.isclose(patched_sum, expected_patched), (
            f"Monkey-patched AtlasView.__getitem__ ignored: got {patched_sum}, expected {expected_patched}"
        )
    finally:
        AtlasView.__getitem__ = orig_gi
    assert math.isclose(traverse_views_sum_weights(G), ref_view_sum, abs_tol=1e-12)
    print("  [PASS] Monkey-patching AtlasView.__getitem__ deoptimizes & restores cleanly")

    orig_iter = AtlasView.__iter__
    try:
        AtlasView.__iter__ = lambda self: iter(())
        assert traverse_views_sum_weights(G) == 0.0
    finally:
        AtlasView.__iter__ = orig_iter
    assert math.isclose(traverse_views_sum_weights(G), ref_view_sum, abs_tol=1e-12)
    print("  [PASS] Monkey-patching AtlasView.__iter__ deoptimizes & restores cleanly")

    # 4. Instance-level override of @cached_property G.adj
    G_custom = nx.path_graph(5)
    for _ in range(5):
        _ = G_custom[0]
    G_custom.__dict__["adj"] = {0: {"custom": 99}}
    assert G_custom[0] == {"custom": 99}
    print("  [PASS] Instance-level override of @cached_property G.__dict__['adj'] respected")

    # 5. Custom callable weight function in Dijkstra
    custom_dijk = nx.single_source_dijkstra_path_length(
        G, 0, weight=lambda u, v, d: d["weight"] * 2.5
    )
    for k, v in custom_dijk.items():
        assert math.isclose(v, ref_dijk_len[k] * 2.5, rel_tol=1e-12, abs_tol=1e-12)
    print("  [PASS] Custom callable weight function in Dijkstra respected")

    # 6. Negative edge weight detection in Dijkstra
    DG = nx.DiGraph()
    DG.add_edge(0, 1, weight=1.0)
    DG.add_edge(0, 2, weight=5.0)
    DG.add_edge(2, 1, weight=-10.0)
    try:
        nx.single_source_dijkstra_path_length(DG, 0)
        raise AssertionError("Expected ValueError on contradictory negative weight path")
    except ValueError as exc:
        assert "negative weights" in str(exc)
    print("  [PASS] Negative weight ValueError in Dijkstra raised identically")

    # 7. PageRank PowerIterationFailedConvergence when max_iter=1
    try:
        _pagerank_python(G, max_iter=1, tol=1e-15)
        raise AssertionError("Expected PowerIterationFailedConvergence")
    except nx.PowerIterationFailedConvergence:
        pass
    print("  [PASS] PageRank PowerIterationFailedConvergence raised identically")

    # 8. Non-integer (string) node labels fallback
    SG = nx.Graph()
    SG.add_edge("alice", "bob", weight=2.0)
    SG.add_edge("bob", "carol", weight=3.0)
    SG.add_edge("alice", "carol", weight=6.0)
    assert list(nx.connected_components(SG)) == [{"alice", "bob", "carol"}]
    assert nx.single_source_shortest_path_length(SG, "alice") == {"alice": 0, "bob": 1, "carol": 1}
    assert nx.dijkstra_path(SG, "alice", "carol") == ["alice", "bob", "carol"]
    assert nx.triangles(SG) == {"alice": 1, "bob": 1, "carol": 1}
    print("  [PASS] String-labeled graph fallback executes identically")
    print()


def bench_workload(name, fn, repeats=7, iters=3):
    # Warmup and measure with graph optimizations OFF
    sys._set_graph_opt(False)
    fn()
    off_times = []
    for _ in range(repeats):
        t0 = time.perf_counter()
        for _ in range(iters):
            res_off = fn()
        t1 = time.perf_counter()
        off_times.append((t1 - t0) / iters)

    # Warmup and measure with graph optimizations ON
    sys._set_graph_opt(True)
    fn()
    on_times = []
    for _ in range(repeats):
        t0 = time.perf_counter()
        for _ in range(iters):
            res_on = fn()
        t1 = time.perf_counter()
        on_times.append((t1 - t0) / iters)

    med_off = statistics.median(off_times) * 1e3
    med_on = statistics.median(on_times) * 1e3
    speedup = med_off / med_on
    return name, med_off, med_on, speedup


def run_benchmarks():
    jit_mode = "Tier 2 JIT (PYTHON_JIT=1)" if os.environ.get("PYTHON_JIT") == "1" else "Tier 1 Interpreter (PYTHON_JIT=0)"
    print("=" * 78)
    print(f"2. NETWORKX 3.7 BENCHMARK SUITE — {jit_mode}")
    print("   Graph: Barabasi-Albert (N=800 nodes, M=4,764 undirected edges / 9,528 arcs)")
    print("=" * 78)

    G = build_benchmark_graph(800, 6, seed=42)

    workloads = [
        (
            "1. View Traversal (G[u][v]['weight'])",
            lambda: traverse_views_sum_weights(G),
            7,
            5,
        ),
        (
            "2. Connected Components (nx.connected_components)",
            lambda: [len(c) for c in nx.connected_components(G)],
            7,
            10,
        ),
        (
            "3. Unweighted SSSP (single_source_shortest_path_length)",
            lambda: nx.single_source_shortest_path_length(G, 0),
            7,
            10,
        ),
        (
            "4. Weighted Dijkstra (single_source_dijkstra + path)",
            lambda: (
                nx.single_source_dijkstra_path_length(G, 0),
                nx.dijkstra_path(G, 0, 799),
            ),
            7,
            3,
        ),
        (
            "5. PageRank Power Iteration (_pagerank_python)",
            lambda: _pagerank_python(G, alpha=0.85, tol=1e-6, max_iter=100),
            7,
            2,
        ),
        (
            "6. Triangle Counting (nx.triangles)",
            lambda: nx.triangles(G),
            7,
            2,
        ),
    ]

    print(f"{'Workload':<54} | {'Std (ms)':>9} | {'Opt (ms)':>9} | {'Speedup':>9}")
    print("-" * 78)
    speedups = []
    for name, fn, repeats, iters in workloads:
        wname, ms_off, ms_on, sp = bench_workload(name, fn, repeats=repeats, iters=iters)
        speedups.append(sp)
        print(f"{wname:<54} | {ms_off:9.3f} | {ms_on:9.3f} | {sp:8.2f}x")

    geomean = math.exp(sum(math.log(s) for s in speedups) / len(speedups))
    print("-" * 78)
    print(f"{'GEOMETRIC MEAN SPEEDUP':<54} | {'':>9} | {'':>9} | {geomean:8.2f}x")
    print("=" * 78)


if __name__ == "__main__":
    run_adversarial_safety_tests()
    run_benchmarks()
