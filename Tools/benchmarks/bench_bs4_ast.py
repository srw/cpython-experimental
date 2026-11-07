"""
Benchmark & Adversarial Verification Suite for Ecosystem #6:
`bs4 4.15.0` (BeautifulSoup) + stdlib `ast` — DOM & AST Tree Traversal,
Pattern Filtering, and Visitor Dispatch.
"""

import ast
import copy
import re
import sys
import time
import bs4
from bs4 import BeautifulSoup, SoupStrainer, Tag, NavigableString


SAMPLE_PYTHON_SRC = '''
import os
import sys
from collections import defaultdict

class DataProcessor:
    """Sample class for AST traversal benchmarks."""
    def __init__(self, config, threshold=10):
        self.config = config
        self.threshold = threshold
        self.cache = {}
        self.stats = defaultdict(int)

    def normalize(self, value, scale=1.0):
        if value is None:
            return 0.0
        if isinstance(value, (int, float)):
            res = (value * scale) + self.threshold
            return res if res > 0 else -res
        return float(len(str(value)))

    def process_batch(self, items):
        results = []
        for idx, item in enumerate(items):
            key = item.get("id", idx)
            if key in self.cache:
                self.stats["hits"] += 1
                results.append(self.cache[key])
                continue
            self.stats["misses"] += 1
            raw = item.get("value", 0)
            norm = self.normalize(raw, scale=1.5)
             tags = [t.strip().lower() for t in item.get("tags", []) if t]
             entry = {
                "key": key,
                "norm": norm,
                "tags": tags,
                "valid": norm >= self.threshold and len(tags) > 0,
            }
            self.cache[key] = entry
            results.append(entry)
        return results

def compute_summary(records):
    total = 0.0
    valid_count = 0
    for rec in records:
        if rec["valid"]:
            total += rec["norm"]
            valid_count += 1
    mean = total / valid_count if valid_count else 0.0
    return {"total": total, "valid": valid_count, "mean": mean}
'''.replace("\n             tags =", "\n            tags =").replace("\n             entry =", "\n            entry =")


def build_sample_html(num_cards=60):
    parts = [
        "<!DOCTYPE html><html><head><title>Benchmark Page</title></head><body>",
        "<header id='top-nav'><nav>",
    ]
    for i in range(10):
        parts.append(f"<a class='nav-link' href='/section/{i}' id='nav-{i}'>Section {i}</a>")
    parts.append("</nav></header><main id='content'>")
    for i in range(num_cards):
        cls = "card featured" if i % 3 == 0 else "card standard"
        kind = "badge" if i % 2 == 0 else "label"
        parts.append(
            f"<div class='{cls}' id='item-{i}' data-index='{i}'>"
            f"<h2 class='card-title'>Card Title {i}</h2>"
            f"<p class='card-body'>Paragraph text for card {i} with <span data-kind='{kind}'>tag-{i}</span>.</p>"
            f"<a class='card-action' href='https://example.com/item/{i}'>Read more {i}</a>"
            f"</div>"
        )
    parts.append("</main></body></html>")
    return "".join(parts)


class BenchmarkVisitor(ast.NodeVisitor):
    def __init__(self):
        self.names = 0
        self.calls = 0
        self.binops = 0
        self.funcs = 0
        self.consts = 0

    def visit_Name(self, node):
        self.names += 1
        self.generic_visit(node)

    def visit_Call(self, node):
        self.calls += 1
        self.generic_visit(node)

    def visit_BinOp(self, node):
        self.binops += 1
        self.generic_visit(node)

    def visit_FunctionDef(self, node):
        self.funcs += 1
        self.generic_visit(node)

    def visit_Constant(self, node):
        self.consts += 1


class BenchmarkTransformer(ast.NodeTransformer):
    def visit_Constant(self, node):
        if isinstance(node.value, int) and not isinstance(node.value, bool):
            node.value = node.value + 1
        return node

    def visit_Name(self, node):
        return node


def collect_semantics(tree, html_doc):
    soup = BeautifulSoup(html_doc, "html.parser")
    out = {}

    # 1. ast.walk, ast.iter_child_nodes, ast.iter_fields
    walk_nodes = list(ast.walk(tree))
    out["walk_types"] = [type(n).__name__ for n in walk_nodes]
    out["child_counts"] = [len(list(ast.iter_child_nodes(n))) for n in walk_nodes[:40]]
    out["field_names"] = [
        [(k, type(v).__name__) for k, v in ast.iter_fields(n)]
        for n in walk_nodes[:40]
    ]
    # Optional field missing/default check
    empty_ret = ast.Return()
    out["empty_return_fields"] = list(ast.iter_fields(empty_ret))

    # 2. ast.NodeVisitor
    v = BenchmarkVisitor()
    v.visit(tree)
    out["visitor_counts"] = (v.names, v.calls, v.binops, v.funcs, v.consts)

    # 3. ast.NodeTransformer (including replacement, None deletion, and list expansion)
    t_tree = copy.deepcopy(tree)
    BenchmarkTransformer().visit(t_tree)
    out["transformed_dump"] = ast.dump(t_tree)

    class ExpandingTransformer(ast.NodeTransformer):
        def visit_Pass(self, node):
            return [ast.Expr(value=ast.Constant(value=1)), ast.Expr(value=ast.Constant(value=2))]
        def visit_Break(self, node):
            return None

    mini = ast.parse("for x in y:\n    pass\n    break\n    z = 1\n")
    ExpandingTransformer().visit(mini)
    out["mini_dump"] = ast.dump(mini)

    # 4. bs4 descendants, Tag.__bool__, Tag.get, Tag.__getitem__
    desc = list(soup.descendants)
    out["desc_count"] = len(desc)
    out["desc_tags"] = [
        (el.name, el.get("id"), el.get("class"), el["id"] if el.get("id") else None, bool(el))
        for el in desc if isinstance(el, Tag)
    ]

    # 5. bs4 find_all / find / SoupStrainer
    out["fa_div_card"] = [t.get("id") for t in soup.find_all("div", class_="card")]
    out["fa_featured"] = [t.get("id") for t in soup.find_all("div", class_="featured")]
    out["fa_a_href"] = [t.get("href") for t in soup.find_all("a", href=True)]
    out["fa_badge"] = [t.string for t in soup.find_all("span", attrs={"data-kind": "badge"})]
    out["fa_multi_limit"] = [(t.name, t.get("class")) for t in soup.find_all(["h2", "p"], limit=15)]
    out["fa_non_rec"] = [t.name for t in soup.find("main").find_all("div", recursive=False)]
    out["fa_regex"] = [t.get("id") for t in soup.find_all("div", id=re.compile(r"^item-[12][0-9]$"))]
    out["fa_callable"] = [t.get("id") for t in soup.find_all(lambda tag: tag.name == "a" and tag.get("id") == "nav-3")]
    out["find_item_42"] = soup.find("div", id="item-42").get("data-index")
    out["find_missing"] = soup.find("div", id="non-existent")

    strainer = SoupStrainer("a", class_="nav-link")
    out["strainer_fa"] = [t.get("id") for t in strainer.find_all(soup.descendants, limit=5)]
    out["strainer_find"] = strainer.find(soup.descendants).get("id")
    out["strainer_filter"] = [t.get("id") for t in strainer.filter(soup.descendants)]

    return out


def run_adversarial_suite():
    tree = ast.parse(SAMPLE_PYTHON_SRC)
    html_doc = build_sample_html(60)

    sys._set_tree_opt(False)
    ref = collect_semantics(tree, html_doc)

    sys._set_tree_opt(True)
    opt = collect_semantics(tree, html_doc)

    for k in ref:
        assert ref[k] == opt[k], f"Semantic mismatch on {k}: {ref[k]!r} != {opt[k]!r}"

    # --- Dynamic Monkey-Patch Deoptimization Checks ---
    soup = BeautifulSoup(html_doc, "html.parser")
    # Warm up fast paths
    for _ in range(15):
        list(ast.walk(tree))
        BenchmarkVisitor().visit(tree)
        list(soup.descendants)
        soup.find_all("div", class_="card")
        tag0 = soup.find("div", id="item-0")
        _ = tag0.get("id")
        _ = tag0["id"]

    # 1. Monkey-patch ast.iter_fields
    orig_iter_fields = ast.iter_fields
    if_calls = 0
    def custom_iter_fields(node):
        nonlocal if_calls
        if_calls += 1
        return orig_iter_fields(node)
    ast.iter_fields = custom_iter_fields
    try:
        list(ast.iter_fields(tree))
        list(ast.iter_child_nodes(tree))
        list(ast.walk(tree))
        BenchmarkVisitor().visit(tree)
        assert if_calls >= 4, f"Expected custom ast.iter_fields to be called, got {if_calls}"
    finally:
        ast.iter_fields = orig_iter_fields

    # 2. Monkey-patch NodeVisitor.visit
    orig_nv_visit = ast.NodeVisitor.visit
    nv_calls = 0
    def custom_nv_visit(self, node):
        nonlocal nv_calls
        nv_calls += 1
        return orig_nv_visit(self, node)
    ast.NodeVisitor.visit = custom_nv_visit
    try:
        BenchmarkVisitor().visit(tree)
        assert nv_calls > 100, f"Expected custom NodeVisitor.visit to be called, got {nv_calls}"
    finally:
        ast.NodeVisitor.visit = orig_nv_visit

    # 3. Monkey-patch Tag.descendants
    orig_desc = Tag.descendants
    desc_calls = 0
    @property
    def custom_desc(self):
        nonlocal desc_calls
        desc_calls += 1
        return orig_desc.fget(self)
    Tag.descendants = custom_desc
    try:
        _ = list(soup.descendants)
        assert desc_calls == 1, f"Expected custom Tag.descendants to be called, got {desc_calls}"
    finally:
        Tag.descendants = orig_desc

    # 4. Monkey-patch SoupStrainer.matches_tag
    orig_mt = SoupStrainer.matches_tag
    mt_calls = 0
    def custom_mt(self, tag):
        nonlocal mt_calls
        mt_calls += 1
        return orig_mt(self, tag)
    SoupStrainer.matches_tag = custom_mt
    try:
        _ = soup.find_all("div", class_="card")
        assert mt_calls > 50, f"Expected custom SoupStrainer.matches_tag to be called, got {mt_calls}"
    finally:
        SoupStrainer.matches_tag = orig_mt

    # 5. Monkey-patch Tag.get and Tag.__getitem__
    orig_get = Tag.get
    orig_getitem = Tag.__getitem__
    get_calls = 0
    getitem_calls = 0
    def custom_get(self, key, default=None):
        nonlocal get_calls
        get_calls += 1
        return orig_get(self, key, default)
    def custom_getitem(self, key):
        nonlocal getitem_calls
        getitem_calls += 1
        return orig_getitem(self, key)
    Tag.get = custom_get
    Tag.__getitem__ = custom_getitem
    try:
        tag0 = soup.find("div", id="item-0")
        assert tag0.get("id") == "item-0"
        assert tag0["id"] == "item-0"
        assert get_calls >= 1 and getitem_calls >= 1
    finally:
        Tag.get = orig_get
        Tag.__getitem__ = orig_getitem

    print("All Ecosystem #6 adversarial & monkey-patch deopt tests PASSED!")


def bench_median(fn, rounds=7):
    fn()  # warmup
    times = []
    for _ in range(rounds):
        t0 = time.perf_counter()
        fn()
        times.append((time.perf_counter() - t0) * 1000.0)
    times.sort()
    return times[len(times) // 2]


def run_benchmarks():
    tree = ast.parse(SAMPLE_PYTHON_SRC)
    html_doc = build_sample_html(60)
    soup = BeautifulSoup(html_doc, "html.parser")
    strainer_nav = SoupStrainer("a", class_="nav-link")
    strainer_card = SoupStrainer("div", class_="card")

    def b_ast_walk():
        for _ in range(200):
            nodes = list(ast.walk(tree))
            for n in nodes[:30]:
                _ = list(ast.iter_child_nodes(n))
                _ = list(ast.iter_fields(n))

    def b_ast_visitor():
        for _ in range(300):
            v = BenchmarkVisitor()
            v.visit(tree)

    tree_pool_off = [copy.deepcopy(tree) for _ in range(150)]
    tree_pool_on = [copy.deepcopy(tree) for _ in range(150)]

    def b_ast_transformer():
        tr = BenchmarkTransformer()
        pool = tree_pool_on if sys_opt_on else tree_pool_off
        for t in pool:
            tr.visit(t)

    def b_bs4_descendants_attrs():
        for _ in range(250):
            cnt = 0
            for el in soup.descendants:
                if el and isinstance(el, Tag):
                    _ = el.get("class")
                    _ = el.get("href")
                    if "id" in el.attrs:
                        _ = el["id"]
                    cnt += 1

    def b_bs4_find_all():
        for _ in range(150):
            _ = soup.find_all("div", class_="card")
            _ = soup.find_all("a", href=True)
            _ = soup.find_all("span", attrs={"data-kind": "badge"})
            _ = soup.find_all(["h2", "p"], limit=25)

    def b_bs4_find_and_strainer():
        for _ in range(250):
            _ = soup.find("div", id="item-42")
            _ = soup.find("a", class_="nav-link")
            _ = strainer_nav.find_all(soup.descendants)
            _ = strainer_card.find(soup.descendants)

    benchmarks = [
        ("ast_walk_iter_fields", b_ast_walk),
        ("ast_node_visitor", b_ast_visitor),
        ("ast_node_transformer", b_ast_transformer),
        ("bs4_descendants_attr_scan", b_bs4_descendants_attrs),
        ("bs4_find_all_queries", b_bs4_find_all),
        ("bs4_find_and_strainer", b_bs4_find_and_strainer),
    ]

    global sys_opt_on
    print(f"\n{'Benchmark':<28} | {'Opt OFF (ms)':>12} | {'Opt ON (ms)':>12} | {'Speedup':>9}")
    print("-" * 70)
    geomean_prod = 1.0
    for name, fn in benchmarks:
        sys_opt_on = False
        sys._set_tree_opt(False)
        t_off = bench_median(fn)

        sys_opt_on = True
        sys._set_tree_opt(True)
        t_on = bench_median(fn)

        sp = t_off / t_on
        geomean_prod *= sp
        print(f"{name:<28} | {t_off:12.2f} | {t_on:12.2f} | {sp:8.2f}x")
    geomean = geomean_prod ** (1.0 / len(benchmarks))
    print("-" * 70)
    print(f"{'Geometric Mean':<28} | {'':>12} | {'':>12} | {geomean:8.2f}x\n")


if __name__ == "__main__":
    run_adversarial_suite()
    run_benchmarks()
