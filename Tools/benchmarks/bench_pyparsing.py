"""
Benchmark and Adversarial Correctness Suite for Ecosystem #5:
pyparsing 3.3.3 — Combinator Grammars & Recursive-Descent Parsing.
"""

import sys
import time
import math
import pyparsing as pp
from pyparsing import (
    Literal,
    Keyword,
    CaselessLiteral,
    CaselessKeyword,
    Word,
    Regex,
    QuotedString,
    CharsNotIn,
    Char,
    Empty,
    NoMatch,
    And,
    MatchFirst,
    Opt,
    ZeroOrMore,
    OneOrMore,
    NotAny,
    FollowedBy,
    Suppress,
    Group,
    Combine,
    Forward,
    DelimitedList,
    ParseResults,
    ParseException,
    ParserElement,
    alphas,
    alphanums,
    nums,
)


# ---------------------------------------------------------------------------
# Grammar 1: INI Configuration Parser
# ---------------------------------------------------------------------------
def make_ini_grammar():
    lbrack = Suppress("[")
    rbrack = Suppress("]")
    eq = Suppress("=")
    ident = Word(alphas + "_", alphanums + "_.-")
    section_header = lbrack + ident("section") + rbrack

    bool_val = Keyword("true") | Keyword("false") | Keyword("yes") | Keyword("no")
    num_val = Combine(Opt("-") + Word(nums) + Opt("." + Word(nums)))
    str_val = QuotedString('"', esc_char="\\") | QuotedString("'", esc_char="\\")
    bare_val = Word(alphanums + "_./:-")
    val_expr = (str_val | bool_val | num_val | bare_val)("val")

    kv_pair = Group(ident("key") + eq + val_expr)
    section = Group(section_header + ZeroOrMore(kv_pair)("items"))
    ini_doc = OneOrMore(section)("sections")
    ini_doc.streamline()
    return ini_doc


INI_SAMPLE = """
[server]
host = "0.0.0.0"
port = 8080
workers = 16
tls_enabled = true
timeout = 30.5
pid_file = /var/run/app.pid

[database]
driver = postgresql
pool_size = 32
max_overflow = 64
auto_reconnect = yes
dsn = "postgres://db.internal:5432/prod"

[cache]
backend = redis
ttl = 300
prefix = "session_v2:"
compression = false

[logging]
level = INFO
format = "json"
output = /var/log/service.log
rotate = true
""".strip()


# ---------------------------------------------------------------------------
# Grammar 2: SQL SELECT Query Parser
# ---------------------------------------------------------------------------
def make_sql_grammar():
    SELECT = CaselessKeyword("SELECT")
    FROM = CaselessKeyword("FROM")
    WHERE = CaselessKeyword("WHERE")
    AND = CaselessKeyword("AND")
    OR = CaselessKeyword("OR")
    ORDER = CaselessKeyword("ORDER")
    BY = CaselessKeyword("BY")
    ASC = CaselessKeyword("ASC")
    DESC = CaselessKeyword("DESC")
    LIMIT = CaselessKeyword("LIMIT")
    AS = CaselessKeyword("AS")

    ident = ~ (SELECT | FROM | WHERE | AND | OR | ORDER | BY | ASC | DESC | LIMIT | AS) + Word(
        alphas + "_", alphanums + "_"
    )
    dotted_ident = Combine(ident + Opt("." + ident))
    col_item = Group(dotted_ident("col") + Opt(Suppress(AS) + ident("alias")))
    col_list = Group(col_item + ZeroOrMore(Suppress(",") + col_item))("columns")

    comp_op = Literal(">=") | Literal("<=") | Literal("<>") | Literal("!=") | Literal("=") | Literal(">") | Literal("<")
    num_lit = Combine(Opt("-") + Word(nums) + Opt("." + Word(nums)))
    str_lit = QuotedString("'", esc_quote="''")
    val_atom = num_lit | str_lit | dotted_ident

    cond = Group(dotted_ident("left") + comp_op("op") + val_atom("right"))
    where_clause = Group(Suppress(WHERE) + cond + ZeroOrMore((AND | OR)("logic") + cond))("where")

    order_item = Group(dotted_ident("col") + Opt(ASC | DESC)("dir"))
    order_clause = Group(Suppress(ORDER + BY) + order_item + ZeroOrMore(Suppress(",") + order_item))("order_by")
    limit_clause = Group(Suppress(LIMIT) + Word(nums)("count"))("limit")

    stmt = (
        SELECT
        + col_list
        + Suppress(FROM)
        + dotted_ident("table")
        + Opt(where_clause)
        + Opt(order_clause)
        + Opt(limit_clause)
    )
    stmt.streamline()
    return stmt


SQL_SAMPLES = [
    "SELECT u.id AS user_id, u.name AS username, u.score, u.status FROM users WHERE u.score >= 100 AND u.status = 'active' AND u.region <> 'eu' ORDER BY u.score DESC, u.id ASC LIMIT 50",
    "SELECT o.order_id, o.total_amount, o.created_at FROM orders WHERE o.total_amount > 25.50 OR o.status = 'priority' ORDER BY o.created_at DESC LIMIT 100",
    "SELECT p.sku AS item_sku, p.price, p.stock FROM inventory WHERE p.stock <= 10 AND p.active = 1 ORDER BY p.price ASC",
]


# ---------------------------------------------------------------------------
# Grammar 3: Recursive-Descent Arithmetic & Function Expression Parser
# ---------------------------------------------------------------------------
def make_arith_grammar():
    expr = Forward()
    integer = Word(nums).set_parse_action(lambda t: int(t[0]))
    ident = Word(alphas + "_", alphanums + "_")

    lparen = Suppress("(")
    rparen = Suppress(")")
    comma = Suppress(",")

    func_call = Group(ident("fn") + lparen + Opt(expr + ZeroOrMore(comma + expr))("args") + rparen)
    atom = func_call | integer | ident | Group(lparen + expr + rparen)

    mul_op = Literal("*") | Literal("/")
    add_op = Literal("+") | Literal("-")

    term = Group(atom + ZeroOrMore(mul_op + atom))
    expr <<= Group(term + ZeroOrMore(add_op + term))
    expr.streamline()
    return expr


ARITH_SAMPLES = [
    "10 + 20 * (30 - 4) + max(100, min(50, 2 * x + 7)) - (a * b + c / d)",
    "compute(alpha + 42 * beta, (100 - 25) * 3 + offset, scale(x, y * 2, z + 9))",
    "(1 + 2 * 3) * (4 + 5 * 6) - (7 * 8 + 9) + f(g(10, 20 + 30), h(40 * 50))",
]


# ---------------------------------------------------------------------------
# Grammar 4: Structured Server Log Line Parser
# ---------------------------------------------------------------------------
def make_log_grammar():
    two_digits = Word(nums, exact=2)
    four_digits = Word(nums, exact=4)
    date_part = Combine(four_digits + "-" + two_digits + "-" + two_digits)
    time_part = Combine(two_digits + ":" + two_digits + ":" + two_digits + "." + Word(nums, exact=3))
    timestamp = (date_part("date") + time_part("time"))

    level = (Keyword("DEBUG") | Keyword("INFO") | Keyword("WARN") | Keyword("ERROR"))("level")
    service = (Suppress("[") + Word(alphas, alphanums + "_-")("service") + Suppress(":")+ Word(nums)("pid") + Suppress("]"))
    method = (Keyword("GET") | Keyword("POST") | Keyword("PUT") | Keyword("DELETE"))("method")
    path = Word(alphanums + "/_.-?&=%")("path")
    status = Word(nums, exact=3).set_parse_action(lambda t: int(t[0]))("status")
    latency = Combine(Word(nums) + Opt("." + Word(nums)) + "ms")("latency")
    msg = QuotedString('"', esc_char="\\")("msg")

    log_line = timestamp + level + service + method + path + status + latency + msg
    log_line.streamline()
    return log_line


LOG_SAMPLES = [
    '2026-11-06 14:23:01.412 INFO [auth-service:4821] POST /api/v2/login 200 12.4ms "user authenticated successfully"',
    '2026-11-06 14:23:02.089 WARN [payment-gw:9102] POST /api/v2/charge 429 85.0ms "rate limit threshold approached"',
    '2026-11-06 14:23:03.774 ERROR [db-proxy:1104] GET /internal/shard/04 503 250.7ms "upstream connection timeout"',
    '2026-11-06 14:23:04.105 DEBUG [cache-worker:3310] DELETE /cache/item/99281 204 1.2ms "evicted stale entry"',
]


# ---------------------------------------------------------------------------
# Grammar 5: JSON-like Nested Document Parser
# ---------------------------------------------------------------------------
def make_json_grammar():
    jval = Forward()
    lbrace, rbrace = Suppress("{"), Suppress("}")
    lbrack, rbrack = Suppress("["), Suppress("]")
    colon, comma = Suppress(":"), Suppress(",")

    jstr = QuotedString('"', esc_char="\\")
    jnum = Combine(Opt("-") + Word(nums) + Opt("." + Word(nums)))
    jbool = Keyword("true") | Keyword("false") | Keyword("null")

    jarray = Group(lbrack + Opt(jval + ZeroOrMore(comma + jval)) + rbrack)
    jmember = Group(jstr("k") + colon + jval("v"))
    jobject = Group(lbrace + Opt(jmember + ZeroOrMore(comma + jmember)) + rbrace)

    jval <<= jobject | jarray | jstr | jnum | jbool
    jval.streamline()
    return jval


JSON_SAMPLE = (
    '{"service": "catalog", "version": 3, "active": true, '
    '"regions": ["us-east", "eu-west", "ap-south"], '
    '"limits": {"rps": 5000, "burst": 10000, "retry": false}, '
    '"nodes": [{"id": "n1", "weight": 10}, {"id": "n2", "weight": 20}, {"id": "n3", "weight": 30}]}'
)


INI_GRAMMAR = make_ini_grammar()
SQL_GRAMMAR = make_sql_grammar()
ARITH_GRAMMAR = make_arith_grammar()
LOG_GRAMMAR = make_log_grammar()
JSON_GRAMMAR = make_json_grammar()


# ---------------------------------------------------------------------------
# Benchmarks
# ---------------------------------------------------------------------------
def bench_ini_config_parse(n=120):
    g = INI_GRAMMAR
    for _ in range(n):
        res = g.parse_string(INI_SAMPLE, parse_all=True)
        _ = res.as_dict()
        _ = res.as_list()
    return res


def bench_sql_select_parse(n=250):
    g = SQL_GRAMMAR
    for _ in range(n):
        for q in SQL_SAMPLES:
            res = g.parse_string(q, parse_all=True)
            _ = res["table"]
            _ = res["columns"].as_list()
    return res


def bench_arith_expr_parse(n=250):
    g = ARITH_GRAMMAR
    for _ in range(n):
        for expr_str in ARITH_SAMPLES:
            res = g.parse_string(expr_str, parse_all=True)
            _ = res.as_list()
    return res


def bench_log_line_parse(n=350):
    g = LOG_GRAMMAR
    for _ in range(n):
        for line in LOG_SAMPLES:
            res = g.parse_string(line, parse_all=True)
            _ = res["status"]
            _ = res["level"]
            _ = res["service"]
            _ = res.get("msg")
    return res


def bench_json_like_parse(n=200):
    g = JSON_GRAMMAR
    for _ in range(n):
        res = g.parse_string(JSON_SAMPLE, parse_all=True)
        _ = res.as_list()
        _ = res.as_dict()
    return res


def bench_parse_results_ops(n=2500):
    tokens_a = ["alpha", "beta", "gamma"]
    tokens_b = ["delta", "epsilon"]
    for _ in range(n):
        r1 = ParseResults(tokens_a, "first", aslist=True, modal=True)
        r2 = ParseResults(tokens_b, "second", aslist=False, modal=True)
        r3 = ParseResults("singleton")
        r1 += r2
        r1 += r3
        r4 = r1 + r2
        if r1 and r4.haskeys():
            _ = r1[0]
            _ = r1[-1]
            _ = r1["second"]
            _ = r1.get("first")
            _ = r1.get("missing", "fallback")
            _ = r4.as_list()
            _ = r1.as_dict()
    return r1


# ---------------------------------------------------------------------------
# Adversarial & Semantic Soundness Tests
# ---------------------------------------------------------------------------
def run_correctness_tests():
    # 1. Verify bit-identical outputs across all 6 benchmarks with opt OFF vs ON
    for bench_fn in (
        lambda: bench_ini_config_parse(2),
        lambda: bench_sql_select_parse(2),
        lambda: bench_arith_expr_parse(2),
        lambda: bench_log_line_parse(2),
        lambda: bench_json_like_parse(2),
        lambda: bench_parse_results_ops(5),
    ):
        sys._set_pyparsing_opt(False)
        ref = bench_fn()
        ref_list = ref.as_list()
        ref_dict = ref.as_dict()

        sys._set_pyparsing_opt(True)
        opt = bench_fn()
        assert opt.as_list() == ref_list, f"as_list mismatch: {opt.as_list()} != {ref_list}"
        assert opt.as_dict() == ref_dict, f"as_dict mismatch: {opt.as_dict()} != {ref_dict}"

    # 2. Verify ParseResults modal vs non-modal named accumulation & indexing
    for mode in (False, True):
        sys._set_pyparsing_opt(mode)
        item = Word(alphas)("word*") + Word(nums)("num")
        g = OneOrMore(item)
        res = g.parse_string("foo 1 bar 2 baz 3", parse_all=True)
        if not mode:
            ref_words = res["word"].as_list()
            ref_num = res["num"]
            ref_dict = res.as_dict()
            ref_list = res.as_list()
        else:
            assert res["word"].as_list() == ref_words
            assert res["num"] == ref_num
            assert res.as_dict() == ref_dict
            assert res.as_list() == ref_list

    # 3. Verify ParseException location, line, col, and message on invalid inputs
    err_cases = [
        (make_ini_grammar(), "[sec\nkey = 123"),
        (make_ini_grammar(), "[sec]\nkey = @@@"),
        (make_sql_grammar(), "SELECT FROM users"),
        (make_sql_grammar(), "SELECT a, b FROM users WHERE x == 1"),
        (make_sql_grammar(), "SELECT a FROM users EXTRA_TRAILING"),
        (make_arith_grammar(), "10 + * 20"),
        (make_log_grammar(), "2026-11-06 14:23:01.412 INVALID [svc:1] GET / 200 1ms \"ok\""),
        (make_json_grammar(), '{"a": [1, 2, }'),
        (Keyword("SELECT") + Word(alphas), "SELECTX foo"),
        (CaselessKeyword("SELECT") + Word(alphas), "select_foo bar"),
        (CaselessLiteral("hello") + Word(nums), "hellx 123"),
        (Word(alphas, min=4), "abc"),
        (Word(alphas, max=3), "abcd"),
        (Word(alphas, exact=3, as_keyword=True), "abcd"),
        (CharsNotIn(",;") + Literal(","), ";abc,"),
        (Char(alphas) + Char(nums), "a_"),
        (~Literal("bad") + Word(alphas), "bad"),
        ( Word(alphas) + FollowedBy(Word(nums)), "abc def"),
    ]
    for grammar, bad_input in err_cases:
        grammar.streamline()
        sys._set_pyparsing_opt(False)
        ref_exc = None
        try:
            grammar.parse_string(bad_input, parse_all=True)
        except ParseException as e:
            ref_exc = (e.loc, e.lineno, e.col, e.msg)
        assert ref_exc is not None, f"Expected ParseException for {bad_input!r}"

        sys._set_pyparsing_opt(True)
        opt_exc = None
        try:
            grammar.parse_string(bad_input, parse_all=True)
        except ParseException as e:
            opt_exc = (e.loc, e.lineno, e.col, e.msg)
        assert opt_exc == ref_exc, f"ParseException mismatch for {bad_input!r}: {opt_exc} != {ref_exc}"

    # 4. Verify parse actions with 0, 1, 2, 3 arities, IndexError, and ParseException in parseAction
    for mode in (False, True):
        sys._set_pyparsing_opt(mode)
        a0 = Word(alphas).set_parse_action(lambda: "CONST")
        a1 = Word(nums).set_parse_action(lambda t: int(t[0]) * 2)
        a2 = Word(alphas).set_parse_action(lambda l, t: f"{t[0]}@{l}")
        a3 = Word(nums).set_parse_action(lambda s, l, t: f"{s[l:l+len(t[0])]}#{l}")
        g = a0 + a1 + a2 + a3
        g.streamline()
        out = g.parse_string("hello 21 world 99", parse_all=True).as_list()
        assert out == ["CONST", 42, "world@9", "99#15"], f"Arity test failed: {out}"

        # Parse action raising ParseException inside MatchFirst backtracking
        even_num = Word(nums).set_parse_action(
            lambda s, l, t: int(t[0]) if int(t[0]) % 2 == 0 else (_ for _ in ()).throw(ParseException(s, l, "not even"))
        )
        fallback_num = Word(nums).set_parse_action(lambda t: f"odd:{t[0]}")
        mf = (even_num | fallback_num)[1, ...]
        mf.streamline()
        assert mf.parse_string("2 3 4 5", parse_all=True).as_list() == [2, "odd:3", 4, "odd:5"]

        # Parse action raising IndexError -> propagated out of parse_string as IndexError
        bad_pa = (Word(alphas).set_parse_action(lambda t: t[99]) | Word(nums))
        bad_pa.streamline()
        try:
            bad_pa.parse_string("abc")
            assert False, "Expected IndexError from parse action"
        except IndexError:
            pass

    # 5. Verify Regex with named groups, QuotedString with escapes, Opt default, Group(aslist=True)
    for mode in (False, True):
        sys._set_pyparsing_opt(mode)
        rx = Regex(r"(?P<year>\d{4})-(?P<month>\d{2})")
        qs = QuotedString('"', esc_char="\\", convert_whitespace_escapes=True)
        opt_def = Opt(Literal("missing"), default="DEF_VAL")
        grp_list = Group(Word(alphas)[1, ...], aslist=True)
        g = rx + qs + opt_def + grp_list
        g.streamline()
        r = g.parse_string(r'2026-11 "line1\n\"quoted\"" alpha beta', parse_all=True)
        if not mode:
            ref_r = (r.as_list(), r["year"], r["month"])
        else:
            assert (r.as_list(), r["year"], r["month"]) == ref_r

    # 6. Verify failAction, debug=True, ignore(), and custom ParserElement subclass
    fail_log = []
    def on_fail(s, loc, expr, err):
        fail_log.append((loc, str(expr)))

    class UpperToken(pp.Token):
        def parseImpl(self, instring, loc, do_actions=True):
            if loc < len(instring) and instring[loc].isupper():
                return loc + 1, instring[loc].lower()
            raise ParseException(instring, loc, "expected uppercase", self)

    for mode in (False, True):
        sys._set_pyparsing_opt(mode)
        fail_log.clear()
        lit_fail = Literal("xyz").set_fail_action(on_fail)
        g = (lit_fail | Word(alphas)) + UpperToken()
        g.ignore(Literal("#") + pp.rest_of_line)
        g.streamline()
        res = g.parse_string("abc # comment here\n Z", parse_all=True)
        if not mode:
            ref_custom = (res.as_list(), list(fail_log))
        else:
            assert (res.as_list(), list(fail_log)) == ref_custom

    # 7. Verify dynamic monkey-patching deoptimization & restoration
    sys._set_pyparsing_opt(True)
    r = ParseResults(["a", "b"], "name")
    orig_getitem = ParseResults.__getitem__
    try:
        ParseResults.__getitem__ = lambda self, k: "PATCHED_GETITEM"
        assert r[0] == "PATCHED_GETITEM"
        assert r["name"] == "PATCHED_GETITEM"
    finally:
        ParseResults.__getitem__ = orig_getitem
    r = ParseResults(["a", "b"], "name")
    assert r[0] == "a"

    orig_iadd = ParseResults.__iadd__
    try:
        def custom_iadd(self, other):
            self._toklist.append("CUSTOM_IADD")
            return self
        ParseResults.__iadd__ = custom_iadd
        r1 = ParseResults(["x"])
        r2 = ParseResults(["y"])
        r1 += r2
        assert r1.as_list() == ["x", "CUSTOM_IADD"]
    finally:
        ParseResults.__iadd__ = orig_iadd


def run_benchmarks(repeats=5):
    benchmarks = [
        ("ini_config_parse", bench_ini_config_parse),
        ("sql_select_parse", bench_sql_select_parse),
        ("arith_expr_parse", bench_arith_expr_parse),
        ("log_line_parse", bench_log_line_parse),
        ("json_like_parse", bench_json_like_parse),
        ("parse_results_ops", bench_parse_results_ops),
    ]

    print("Running correctness and adversarial soundness tests...")
    run_correctness_tests()
    print("All correctness tests passed!\n")

    print(f"{'Benchmark':<22} | {'Baseline (ms)':>14} | {'Optimized (ms)':>14} | {'Speedup':>9}")
    print("-" * 68)

    ratios = []
    for name, fn in benchmarks:
        # Warmup
        sys._set_pyparsing_opt(False)
        fn()
        base_times = []
        for _ in range(repeats):
            t0 = time.perf_counter()
            fn()
            base_times.append((time.perf_counter() - t0) * 1000.0)
        base_med = sorted(base_times)[repeats // 2]

        sys._set_pyparsing_opt(True)
        fn()
        opt_times = []
        for _ in range(repeats):
            t0 = time.perf_counter()
            fn()
            opt_times.append((time.perf_counter() - t0) * 1000.0)
        opt_med = sorted(opt_times)[repeats // 2]

        speedup = base_med / opt_med
        ratios.append(speedup)
        print(f"{name:<22} | {base_med:>14.2f} | {opt_med:>14.2f} | {speedup:>8.2f}x")

    geomean = math.exp(sum(math.log(r) for r in ratios) / len(ratios))
    print("-" * 68)
    print(f"{'Geometric Mean':<22} | {'':>14} | {'':>14} | {geomean:>8.2f}x")


if __name__ == "__main__":
    run_benchmarks()
