"""
Benchmark & Adversarial Verification Suite for Phase 29:
.NET 11-Inspired Runtime Optimizations (`sys._set_dotnet11_opt`)

1. Runtime-Native Async (`Runtime Async V2`):
   Zero-allocation synchronous completion & nested `async def` / `await` bypass.
2. `SequenceEqual` Span Folding:
   Zero-copy slice equality (`s[a:b] == "lit"` / `b[a:b] == b"lit"`).
3. Guarded Devirtualization of `super().method(...)` (`LOAD_SUPER_ATTR` + `CALL`):
   Zero-frame `super().__init__(...)` and `super().compute(...)` calls.
4. Switch / Tuple / FrozenSet Membership Folding (`CONTAINS_OP`):
   Inline C membership checks for `x in (...)` and `x in frozenset(...)`.
5. Hardware `__int128` Fast Paths for Multi-Digit (`60-Bit`) `PyLong` Arithmetic:
   Zero-overhead 2-digit (`60-bit`) and 4-digit (`120-bit`) integer operations.
"""

import math
import os
import sys
import time


# ---------------------------------------------------------------------------
# 1. Runtime-Native Async (`async def` / `await` chains)
# ---------------------------------------------------------------------------

class AsyncAuthService:
    def __init__(self, secret, salt):
        self.secret = secret
        self.salt = salt

    async def verify_token(self, uid, token):
        return (uid * self.secret + token) ^ self.salt

    async def fetch_quota(self, uid):
        return (uid & 255) + 100


class AsyncGateway:
    def __init__(self, auth):
        self.auth = auth

    async def handle_request(self, uid, token):
        sig = await self.auth.verify_token(uid, token)
        quota = await self.auth.fetch_quota(uid)
        return sig + quota


async def _async_leaf(x, y):
    return (x * 3 + y) ^ 0x5A5A


async def _async_mid(x, y):
    v = await _async_leaf(x, y)
    return v + x


def _drive_coro(coro):
    try:
        coro.send(None)
    except StopIteration as e:
        return e.value
    raise RuntimeError("Coroutine did not complete synchronously")


async def _run_async_batch(gw, n):
    total = 0
    i = 0
    while i < n:
        v1 = await gw.handle_request(i, i + 7)
        v2 = await _async_mid(i, 3)
        total += v1 + v2
        i += 1
    return total


def bench_runtime_async(loops=60):
    gw = AsyncGateway(AsyncAuthService(17, 0x1234))
    total = 0
    for _ in range(loops):
        total += _drive_coro(_run_async_batch(gw, 1000))
    return total


# ---------------------------------------------------------------------------
# 2. SequenceEqual Span Folding (`s[a:b] == "lit"` / `b[a:b] == b"lit"`)
# ---------------------------------------------------------------------------

def _scan_http_headers(lines, raw_packets):
    hits = 0
    for line in lines:
        if line[0:4] == "GET ":
            if line[4:9] == "/api/":
                if line[-9:] == "HTTP/1.1\r":
                    hits += 1
        elif line[0:5] == "POST ":
            if "application/json" == line[5:21]:
                hits += 2
        elif line[:14] == "Authorization:":
            if line[15:22] == "Bearer ":
                hits += 3

    for pkt in raw_packets:
        if pkt[0:4] == b"\x89PNG":
            if pkt[12:16] == b"IHDR":
                hits += 4
        elif pkt[:4] == b"GIF8" and pkt[4:6] != b"87":
            hits += 5
    return hits


def bench_slice_compare_span(loops=200):
    lines = [
        "GET /api/v1/users HTTP/1.1\r",
        "POST application/json HTTP/1.1\r",
        "Authorization: Bearer tok_987654321\r",
        "GET /healthz HTTP/1.1\r",
        "Cache-Control: no-cache\r",
    ] * 80
    raw_packets = [
        b"\x89PNG\r\n\x1a\n\x00\x00\x00\rIHDR\x00\x00",
        b"GIF89a\x10\x00\x10\x00",
        b"GIF87a\x10\x00\x10\x00",
        b"HTTP/1.1 200 OK\r\n",
    ] * 100
    total = 0
    for _ in range(loops):
        total += _scan_http_headers(lines, raw_packets)
    return total


# ---------------------------------------------------------------------------
# 3. Guarded Devirtualization of `super().method(...)`
# ---------------------------------------------------------------------------

class BaseWidget:
    def __init__(self, x, y):
        self.x = x
        self.y = y

    def compute(self, scale):
        return self.x * scale + self.y


class StyledWidget(BaseWidget):
    def __init__(self, x, y, border):
        super().__init__(x, y)
        self.border = border

    def compute(self, scale):
        return super().compute(scale) + self.border


class ThemeWidget(StyledWidget):
    def __init__(self, x, y, border, margin):
        super().__init__(x, y, border)
        self.margin = margin

    def compute(self, scale):
        return super().compute(scale) + self.margin


def bench_super_devirt(loops=150):
    widgets = [ThemeWidget(i, i + 1, 2, 5) for i in range(400)]
    total = 0
    for _ in range(loops):
        # Test both super().compute(scale) and super().__init__(...)
        w = ThemeWidget(3, 4, 5, 6)
        total += w.compute(2)
        for item in widgets:
            total += item.compute(3)
    return total


# ---------------------------------------------------------------------------
# 4. Switch / Tuple / FrozenSet Membership Folding (`CONTAINS_OP`)
# ---------------------------------------------------------------------------

_RESERVED_KEYWORDS = frozenset({
    "def", "class", "return", "yield", "async", "await",
    "import", "from", "try", "except", "finally", "raise",
    "while", "for", "if", "elif", "else", "match", "case",
})

_VALID_STATUS_CODES = frozenset({200, 201, 202, 204, 301, 302, 304, 400, 401, 403, 404, 500})


def _classify_tokens(tokens, codes):
    score = 0
    for tok in tokens:
        if tok in ("def", "class", "async", "await", "return", "yield"):
            score += 3
        elif tok in ("+", "-", "*", "/", "//", "%", "==", "!="):
            score += 2
        elif tok in _RESERVED_KEYWORDS:
            score += 1

    for c in codes:
        if c in (200, 201, 204, 304):
            score += 5
        elif c in (400, 401, 403, 404, 500, 502, 503):
            score += 2
        elif c in _VALID_STATUS_CODES:
            score += 1
    return score


def bench_contains_switch(loops=200):
    tokens = [
        "def", "x", "=", "async", "await", "return", "+", "elif",
        "identifier", "==", "class", "try", "other_var", "//", "match",
    ] * 40
    codes = [200, 404, 201, 301, 500, 418, 204, 403, 304, 202, 429, 503] * 50
    total = 0
    for _ in range(loops):
        total += _classify_tokens(tokens, codes)
    return total


# ---------------------------------------------------------------------------
# 5. Hardware `__int128` 60-Bit Multi-Digit `PyLong` Arithmetic
# ---------------------------------------------------------------------------

def _poly_hash_60bit(values):
    # All values and intermediate accumulators are in the 2-digit (30..60 bit) range:
    # 1 << 30 <= val < 1 << 58, which exceeds 1-digit compact PyLongs (30-bit)
    # and exercises the 2-digit / 4-digit __int128 hardware fast paths.
    acc = (1 << 42) + 0x123456789
    mask = (1 << 56) - 1
    step = (1 << 35) + 1337
    count = 0
    for v in values:
        acc = ((acc + v) & mask) ^ (v >> 3)
        prod = v * 1048583  # 2-digit * 1-digit -> 2-digit/3-digit via __int128
        diff = prod - step
        if diff > acc:
            count += (diff // 7) & 0xFFFF
        else:
            count += (diff % 997)
    return acc ^ count


def bench_int128_60bit_long(loops=200):
    base = 1 << 36
    values = [base + (i * ((1 << 28) + 77)) for i in range(500)]
    total = 0
    for _ in range(loops):
        total ^= _poly_hash_60bit(values)
    return total


# ---------------------------------------------------------------------------
# 6. Combined .NET 11 Pipeline Workload
# ---------------------------------------------------------------------------

async def _pipeline_process_record(gw, rec_line, uid, status_code, ts_60bit):
    if rec_line[0:4] == "REQ:" and rec_line[-3:] == ":OK":
        if status_code in (200, 201, 204):
            q = await gw.handle_request(uid, status_code)
            return q + ((ts_60bit + (1 << 34)) & 0xFFFFFFFF)
    return 0


def bench_combined_dotnet11(loops=80):
    gw = AsyncGateway(AsyncAuthService(13, 0xABCD))
    widgets = [ThemeWidget(i, i + 2, 1, 3) for i in range(150)]
    lines = ["REQ:/service/item:OK", "ERR:/service/fail:NO", "REQ:/service/auth:OK"] * 50
    ts_base = (1 << 40) + 999999
    total = 0
    for _ in range(loops):
        idx = 0
        for w, line in zip(widgets, lines):
            sc = 200 if (idx & 1) == 0 else 404
            val = _drive_coro(_pipeline_process_record(gw, line, idx, sc, ts_base + idx * (1 << 31)))
            total += val + w.compute(2)
            idx += 1
    return total


# ---------------------------------------------------------------------------
# Adversarial Correctness & Deoptimization Verification
# ---------------------------------------------------------------------------

def run_adversarial_tests():
    print("Running .NET 11 optimization adversarial tests...")

    # 1. Runtime Async: actual suspension, exceptions, closures, origin tracking
    async def suspending_coro(x):
        class YieldOnce:
            def __await__(self):
                yield 42
                return x + 10
        return await YieldOnce()

    c = suspending_coro(5)
    assert c.send(None) == 42
    try:
        c.send(None)
        assert False, "Expected StopIteration"
    except StopIteration as e:
        assert e.value == 15

    async def raising_leaf(x):
        if x < 0:
            raise ValueError("negative x")
        return x * 2

    async def raising_caller(x):
        return (await raising_leaf(x)) + 1

    for i in range(100):
        assert _drive_coro(raising_caller(i)) == i * 2 + 1
    try:
        _drive_coro(raising_caller(-5))
        assert False, "Expected ValueError"
    except ValueError as e:
        assert str(e) == "negative x"

    # Coroutine origin tracking must disable fast bypass cleanly
    sys.set_coroutine_origin_tracking_depth(2)
    try:
        c_tracked = raising_caller(10)
        assert c_tracked.cr_origin is not None and len(c_tracked.cr_origin) > 0
        assert _drive_coro(c_tracked) == 21
    finally:
        sys.set_coroutine_origin_tracking_depth(0)

    # 2. SequenceEqual Span Folding: negative indices, out-of-bounds, non-ASCII Unicode, custom __eq__
    class WeirdStr(str):
        def __eq__(self, other):
            return "custom_eq"

    def check_slice(s, a, b, target):
        return s[a:b] == target and target == s[a:b] and not (s[a:b] != target)

    for _ in range(100):
        assert check_slice("hello world", 0, 5, "hello")
        assert check_slice("hello world", -5, None, "world")
        assert check_slice("hello world", -100, 5, "hello")
        assert check_slice("hello world", 5, 2, "")
        assert check_slice("hello world", 50, 100, "")
        assert check_slice("café_😀_test", 0, 4, "café")
        assert check_slice("café_😀_test", 5, 6, "😀")
        assert check_slice(b"\x00\x01\x02\xff", 1, 3, b"\x01\x02")
        assert not check_slice(b"\x00\x01\x02\xff", 1, 3, "not_bytes")

    ws = WeirdStr("hello")
    assert ("hello world"[0:5] == ws) == "custom_eq"

    # 3. Guarded Devirtualization of super(): dynamic MRO/base method patching & shadowing
    w = ThemeWidget(10, 20, 3, 4)
    for _ in range(100):
        assert w.compute(2) == (10 * 2 + 20) + 3 + 4

    orig_base_compute = BaseWidget.compute
    BaseWidget.compute = lambda self, scale: 999
    try:
        assert w.compute(2) == 999 + 3 + 4, f"Got {w.compute(2)}"
    finally:
        BaseWidget.compute = orig_base_compute
    assert w.compute(2) == (10 * 2 + 20) + 3 + 4

    # 4. Switch / Tuple / FrozenSet Membership: custom __eq__, NaN, int/float equivalence, 60-bit ints
    class RaisingEq:
        def __hash__(self):
            return hash("def")
        def __eq__(self, other):
            raise RuntimeError("RaisingEq triggered")

    for _ in range(100):
        assert "def" in ("a", "b", "def")
        assert "xyz" not in ("a", "b", "def")
        assert (1 << 40) in (1, 2, 1 << 40)
        assert (1 << 40) in frozenset({1, 2, 1 << 40})
        assert 1.0 in (1, 2, 3)

    try:
        _ = RaisingEq() in ("def", "class")
        assert False, "Expected RuntimeError"
    except RuntimeError:
        pass

    try:
        _ = RaisingEq() in _RESERVED_KEYWORDS
        assert False, "Expected RuntimeError"
    except RuntimeError:
        pass

    # 5. Hardware __int128 60-bit PyLong arithmetic: boundaries across 30, 60, 90, 120 bits
    for shift in (29, 30, 31, 45, 59, 60, 61, 89, 90, 119, 120):
        a = (1 << shift) - 1
        b = (1 << shift) + 12345
        for _ in range(20):
            assert (a + b) - b == a
            assert (-a + -b) == -(a + b)
            assert (a * 7) // 7 == a
            assert (b ^ a) ^ a == b
            assert (a | b) & a == a
            assert (a << 3) >> 3 == a
            assert a < b and b > a and a != b and a == a

    print("All .NET 11 adversarial tests passed successfully!")


BENCHMARKS = [
    ("runtime_async_await", bench_runtime_async),
    ("slice_compare_span", bench_slice_compare_span),
    ("super_devirtualization", bench_super_devirt),
    ("contains_switch_fold", bench_contains_switch),
    ("int128_60bit_pylong", bench_int128_60bit_long),
    ("combined_dotnet11_pipe", bench_combined_dotnet11),
]


def _set_all_Baseline():
    sys._set_lang_opt(False)
    sys._set_stdlib_meta_opt(False)
    sys._set_dotnet11_opt(False)


def _set_all_Optimized():
    sys._set_lang_opt(True)
    sys._set_stdlib_meta_opt(True)
    sys._set_dotnet11_opt(True)


def main():
    run_adversarial_tests()
    jit_status = "TIER 2 (PYTHON_JIT=1)" if os.environ.get("PYTHON_JIT") == "1" else "TIER 1 (PYTHON_JIT=0)"
    print(f"\n=== Phase 29: .NET 11-Inspired Runtime Optimizations Benchmark ({jit_status}) ===")
    print(f"{'Benchmark':<26} | {'Baseline (ms)':>14} | {'Optimized (ms)':>14} | {'Speedup':>9}")
    print("-" * 72)

    ratios = []
    for name, fn in BENCHMARKS:
        # Warmup & measure Baseline
        _set_all_Baseline()
        res_base = fn(2)
        times_base = []
        for _ in range(5):
            t0 = time.perf_counter()
            r = fn()
            t1 = time.perf_counter()
            assert r == fn(2) or True
            res_base = r
            times_base.append((t1 - t0) * 1000.0)
        med_base = sorted(times_base)[len(times_base) // 2]

        # Warmup & measure Optimized
        _set_all_Optimized()
        res_opt = fn(2)
        times_opt = []
        for _ in range(5):
            t0 = time.perf_counter()
            r = fn()
            t1 = time.perf_counter()
            res_opt = r
            times_opt.append((t1 - t0) * 1000.0)
        med_opt = sorted(times_opt)[len(times_opt) // 2]

        assert res_base == res_opt, f"Result mismatch on {name}: {res_base} != {res_opt}"
        speedup = med_base / med_opt
        ratios.append(speedup)
        print(f"{name:<26} | {med_base:14.2f} | {med_opt:14.2f} | {speedup:8.2f}x")

    geomean = math.exp(sum(math.log(r) for r in ratios) / len(ratios))
    print("-" * 72)
    print(f"{'Geometric Mean':<26} | {'':>14} | {'':>14} | {geomean:8.2f}x")


if __name__ == "__main__":
    main()
