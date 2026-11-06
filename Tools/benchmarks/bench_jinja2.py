"""
Ecosystem #4 Benchmark & Adversarial Parity Suite:
Template Compilation & High-Throughput String Rendering (`jinja2 3.1.6` & `markupsafe`)

Verifies exact HTML output parity and monkey-patch deoptimization safety, then
benchmarks A/B speedups (`sys._set_jinja_opt(False)` vs `sys._set_jinja_opt(True)`)
across 7 template & string rendering workloads.
"""

import dataclasses
import statistics
import sys
import time

import jinja2
import jinja2.environment
import jinja2.filters
import jinja2.runtime
import markupsafe
import markupsafe._native


@dataclasses.dataclass
class UserModel:
    id: int
    name: str
    email: str
    role: str
    active: bool
    score: float
    bio: markupsafe.Markup


class CustomBadge:
    def __init__(self, label: str):
        self.label = label

    def __html__(self) -> str:
        return f'<span class="badge">{self.label}</span>'


class HybridContainer:
    def __init__(self, attr_val: str, map_data: dict):
        self.attr_val = attr_val
        self._map = map_data

    def __getitem__(self, key):
        return self._map[key]


def verify_adversarial_parity():
    print("=== Adversarial Output & Safety Parity Suite ===")

    # 1. markupsafe.escape, _escape_inner, soft_str across ASCII, Unicode, HTML chars, Markup, ints, custom __html__
    test_inputs = [
        "",
        "plain_ascii_string_without_special_chars_1234567890",
        "Tom & Jerry <\"friends\"> 'forever'",
        "Unicode Latin1: café & résumé <2026>",
        "Unicode UCS2: 日本語 & <テンプレート> 'テスト'",
        "Unicode UCS4: 🚀 & <🔥> '✨' \"🌟\"",
        0,
        -42,
        123456789,
        3.14159,
        None,
        True,
        False,
        markupsafe.Markup("<b>Already &amp; Safe</b>"),
        CustomBadge("Verified"),
    ]

    for inp in test_inputs:
        sys._set_jinja_opt(False)
        ref_esc = markupsafe.escape(inp)
        ref_soft = markupsafe.soft_str(inp)
        ref_inner = markupsafe._native._escape_inner(inp) if type(inp) is str else None

        sys._set_jinja_opt(True)
        for _ in range(15):
            opt_esc = markupsafe.escape(inp)
            opt_soft = markupsafe.soft_str(inp)
            opt_inner = markupsafe._native._escape_inner(inp) if type(inp) is str else None

        assert opt_esc == ref_esc and type(opt_esc) is markupsafe.Markup, (
            f"escape mismatch on {inp!r}: {opt_esc!r} vs {ref_esc!r}"
        )
        assert opt_soft == ref_soft and type(opt_soft) is type(ref_soft), (
            f"soft_str mismatch on {inp!r}: {opt_soft!r} vs {ref_soft!r}"
        )
        if ref_inner is not None:
            assert opt_inner == ref_inner and type(opt_inner) is str, (
                f"_escape_inner mismatch on {inp!r}: {opt_inner!r} vs {ref_inner!r}"
            )

    print("  [PASS] markupsafe.escape / _escape_inner / soft_str (ASCII, Latin-1, UCS-2, UCS-4, Markup, __html__)")

    # 2. Complex Jinja2 template parity (dict rows, dataclass models, hybrid objects, missing keys, loop vars, filters)
    env = jinja2.Environment(autoescape=True)
    tmpl = env.from_string("""<!DOCTYPE html>
<html>
<head><title>{{ page_title|upper }} - {{ subtitle|default('Welcome', true) }}</title></head>
<body>
  <h1>{{ header_badge }}</h1>
  <table id="users">
  {% for u in users %}
    <tr class="{{ 'row-first' if loop.first else '' }} {{ 'row-last' if loop.last else '' }} {{ 'even' if loop.index0 % 2 == 0 else 'odd' }}">
      <td>{{ loop.index }}</td>
      <td>{{ u.name|upper }}</td>
      <td>{{ u['email']|lower }}</td>
      <td>{{ u.nickname|default('no-nick') }}</td>
      <td>{{ u['missing_field']|default('fallback-val') }}</td>
      <td>{{ ''|default('empty-str-default', true) }}</td>
      <td>{{ u.score }}</td>
      <td>{{ u.bio }}</td>
    </tr>
  {% endfor %}
  </table>
  <ul id="models">
  {% for m in models %}
    <li data-id="{{ m.id }}" class="{{ 'active' if m.active else 'inactive' }}">
      {{ loop.index }}/{{ loop.length }}: {{ m.name }} ({{ m.role|lower }}) - {{ m.bio }} - {{ m.nonexistent|default('none') }}
    </li>
  {% endfor %}
  </ul>
  <div id="hybrid">{{ hybrid.attr_val }} | {{ hybrid.map_key }} | {{ hybrid['attr_val'] }} | {{ hybrid['map_key'] }} | {{ seq[1] }} | {{ seq[-1] }}</div>
</body>
</html>""")

    users_data = [
        {
            "name": f"User {i} & <Group \"{i % 3}\"> 'O'Connor'",
            "email": f"USER_{i}@EXAMPLE.COM",
            "score": i * 12.5,
            "bio": markupsafe.Markup(f"<em>Bio #{i}</em>"),
            **({"nickname": f"nick_{i}"} if i % 2 == 0 else {}),
        }
        for i in range(25)
    ]
    models_data = [
        UserModel(
            id=i,
            name=f"Model <{i}> & 'Co'",
            email=f"m{i}@test.org",
            role="ADMIN" if i % 3 == 0 else "MEMBER",
            active=(i % 2 == 0),
            score=float(i * 10),
            bio=markupsafe.Markup(f"<strong>Model {i}</strong>"),
        )
        for i in range(25)
    ]
    hybrid_obj = HybridContainer("Attr & <Val>", {"map_key": "Map & 'Val'"})
    render_kwargs = dict(
        page_title="Dashboard & <Report>",
        subtitle="",
        header_badge=CustomBadge("Live & Ready"),
        users=users_data,
        models=models_data,
        hybrid=hybrid_obj,
        seq=["first", "second & <2>", "third"],
    )

    sys._set_jinja_opt(False)
    ref_html = tmpl.render(**render_kwargs)

    sys._set_jinja_opt(True)
    for _ in range(15):
        opt_html = tmpl.render(**render_kwargs)
        assert opt_html == ref_html, "Complex template HTML output mismatch!"

    print("  [PASS] Complex Jinja2 template rendering parity (dicts, dataclasses, LoopContext, filters, Undefined)")

    # 3. Monkey-patch safety check on Environment.getattr
    orig_getattr = jinja2.environment.Environment.getattr
    try:
        def custom_getattr(self, obj, attr):
            val = orig_getattr(self, obj, attr)
            if isinstance(val, str) and attr == "name":
                return f"[PATCHED:{val}]"
            return val

        jinja2.environment.Environment.getattr = custom_getattr
        sys._set_jinja_opt(False)
        ref_patched = tmpl.render(**render_kwargs)
        sys._set_jinja_opt(True)
        opt_patched = tmpl.render(**render_kwargs)
        assert opt_patched == ref_patched and "[PATCHED:" in opt_patched, (
            "Monkey-patch on Environment.getattr was not respected!"
        )
    finally:
        jinja2.environment.Environment.getattr = orig_getattr

    # Verify fast path resumes cleanly after restoring Environment.getattr
    assert tmpl.render(**render_kwargs) == ref_html
    print("  [PASS] Monkey-patch safety & restoration on Environment.getattr")
    print()


def run_ab(name: str, fn, iters: int, rounds: int = 5):
    # Warmup
    sys._set_jinja_opt(False)
    fn(max(10, iters // 20))
    sys._set_jinja_opt(True)
    fn(max(10, iters // 20))

    off_times = []
    on_times = []
    for _ in range(rounds):
        sys._set_jinja_opt(False)
        t0 = time.perf_counter()
        res_off = fn(iters)
        t1 = time.perf_counter()
        off_times.append(t1 - t0)

        sys._set_jinja_opt(True)
        t0 = time.perf_counter()
        res_on = fn(iters)
        t1 = time.perf_counter()
        on_times.append(t1 - t0)

        assert res_off == res_on, f"Result mismatch in {name}"

    med_off = statistics.median(off_times) * 1000.0
    med_on = statistics.median(on_times) * 1000.0
    speedup = med_off / med_on if med_on > 0 else 0.0
    print(f"| {name:<54} | {med_off:8.2f} ms | {med_on:8.2f} ms | **{speedup:5.2f}x** |")
    return med_off, med_on, speedup


def main():
    verify_adversarial_parity()

    esc = markupsafe.escape
    soft = markupsafe.soft_str
    plain_strs = [f"username_item_record_{i}_normal_ascii" for i in range(50)]
    html_strs = [f"Tom & Jerry <\"user_{i}\"> 'profile'" for i in range(50)]
    ints_list = [i * 100 + 7 for i in range(50)]
    safe_markups = [markupsafe.Markup(f"<span>Safe Item {i}</span>") for i in range(50)]

    env = jinja2.Environment(autoescape=True)
    env_getattr = env.getattr
    env_getitem = env.getitem

    dict_rows = [
        {
            "id": i,
            "name": f"User {i} & <Team>",
            "email": f"user{i}@example.com",
            "role": "admin" if i % 3 == 0 else "user",
            "active": (i % 2 == 0),
            "score": i * 10,
        }
        for i in range(50)
    ]
    model_rows = [
        UserModel(
            id=i,
            name=f"User {i} & <Team>",
            email=f"user{i}@example.com",
            role="admin" if i % 3 == 0 else "user",
            active=(i % 2 == 0),
            score=float(i * 10),
            bio=markupsafe.Markup(f"<b>Bio {i}</b>"),
        )
        for i in range(50)
    ]

    tmpl_dict_table = env.from_string("""<table>
{% for u in users %}
  <tr class="{{ 'active' if u.active else 'inactive' }}">
    <td>{{ loop.index }}</td>
    <td>{{ u.name }}</td>
    <td>{{ u['email'] }}</td>
    <td>{{ u.role }}</td>
    <td>{{ u.score }}</td>
  </tr>
{% endfor %}
</table>""")

    tmpl_model_list = env.from_string("""<ul>
{% for m in models %}
  <li data-id="{{ m.id }}" class="{{ 'active' if m.active else 'inactive' }}">
    {{ loop.index }}. {{ m.name }} ({{ m.email }}) - {{ m.bio }} [{{ m.score }}]
  </li>
{% endfor %}
</ul>""")

    tmpl_filters = env.from_string("""<div>
{% for u in users %}
  <p>{{ u.name|upper }} | {{ u.role|lower }} | {{ u.email|default('N/A') }} | {{ u.missing_key|default('fallback') }}</p>
{% endfor %}
</div>""")

    ctx_sample = tmpl_dict_table.new_context({"users": dict_rows, "title": "Main", "count": 50})
    resolve_fn = ctx_sample.resolve_or_missing
    UndefinedCls = jinja2.runtime.Undefined
    LoopContextCls = jinja2.runtime.LoopContext

    def bench_escape_mixed(n: int):
        last = None
        for _ in range(n):
            for s in plain_strs:
                last = esc(s)
            for s in html_strs:
                last = esc(s)
            for v in ints_list:
                last = esc(v)
        return last

    def bench_escape_markup_and_soft_str(n: int):
        last = None
        for _ in range(n):
            for m in safe_markups:
                last = esc(m)
                last = soft(m)
            for s in plain_strs:
                last = soft(s)
        return last

    def bench_env_getattr_getitem(n: int):
        last = None
        for _ in range(n):
            for r in dict_rows:
                last = env.getattr(r, "name")
                last = env.getattr(r, "active")
                last = env.getitem(r, "email")
                last = env.getattr(r, "score")
            for m in model_rows:
                last = env.getattr(m, "name")
                last = env.getattr(m, "active")
                last = env.getattr(m, "score")
        return last

    def bench_context_and_loop(n: int):
        total = 0
        for _ in range(n):
            u = resolve_fn("users")
            t = resolve_fn("title")
            miss = resolve_fn("nonexistent")
            lc = LoopContextCls(u, UndefinedCls)
            for item, loop_obj in lc:
                total += env.getattr(loop_obj, "index")
        return total

    def bench_render_dict_table(n: int):
        out = ""
        for _ in range(n):
            out = tmpl_dict_table.render(users=dict_rows)
        return out

    def bench_render_model_list(n: int):
        out = ""
        for _ in range(n):
            out = tmpl_model_list.render(models=model_rows)
        return out

    def bench_render_filters(n: int):
        out = ""
        for _ in range(n):
            out = tmpl_filters.render(users=dict_rows)
        return out

    print("| Workload | Opt OFF (ms) | Opt ON (ms) | Speedup |")
    print("|---|---:|---:|---:|")
    results = [
        run_ab("1. `markupsafe.escape` (plain + HTML chars + ints)", bench_escape_mixed, 600),
        run_ab("2. `markupsafe.escape(Markup)` + `soft_str`", bench_escape_markup_and_soft_str, 1200),
        run_ab("3. `Environment.getattr` & `getitem` (dict + dataclass)", bench_env_getattr_getitem, 300),
        run_ab("4. `Context.resolve_or_missing` + `LoopContext` iter", bench_context_and_loop, 600),
        run_ab("5. Jinja2 HTML Table Render (50 dict rows, autoescape)", bench_render_dict_table, 250),
        run_ab("6. Jinja2 Model List Render (50 `@dataclass` rows)", bench_render_model_list, 250),
        run_ab("7. Jinja2 Filter-Heavy Render (`|upper`, `|lower`, `|default`)", bench_render_filters, 200),
    ]
    geomean = 1.0
    for _, _, sp in results:
        geomean *= sp
    geomean = geomean ** (1.0 / len(results))
    print(f"| **Geometric Mean** | | | **{geomean:5.2f}x** |")


if __name__ == "__main__":
    main()
