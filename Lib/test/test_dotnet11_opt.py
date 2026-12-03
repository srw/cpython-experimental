import sys
import unittest


class TestDotnet11RuntimeOptimizations(unittest.TestCase):
    def setUp(self):
        sys._set_dotnet11_opt(True)
        sys._set_stdlib_meta_opt(True)
        sys._set_lang_opt(True)

    def tearDown(self):
        sys._set_dotnet11_opt(True)
        sys._set_stdlib_meta_opt(True)
        sys._set_lang_opt(True)

    def _drive(self, coro):
        try:
            coro.send(None)
        except StopIteration as e:
            return e.value
        self.fail("Coroutine did not complete synchronously")

    def test_runtime_async_sync_completion_and_nesting(self):
        class Storage:
            def __init__(self, offset):
                self.offset = offset

            async def read_val(self, key):
                return (key * 3 + self.offset) ^ 0xFF

            async def write_and_read(self, key, delta):
                v = await self.read_val(key)
                return v + delta

        class Controller:
            def __init__(self, store):
                self.store = store

            async def process(self, k):
                a = await self.store.write_and_read(k, 10)
                b = await self.store.read_val(k + 1)
                return a + b

        ctrl = Controller(Storage(7))
        for i in range(120):
            expected = (((i * 3 + 7) ^ 0xFF) + 10) + (((i + 1) * 3 + 7) ^ 0xFF)
            self.assertEqual(self._drive(ctrl.process(i)), expected)

        # Also test pre-allocated coroutine sent via SEND / SEND_GEN
        for i in range(120):
            coro = ctrl.store.write_and_read(i, 5)
            expected = ((i * 3 + 7) ^ 0xFF) + 5
            self.assertEqual(self._drive(coro), expected)

    def test_runtime_async_suspension_and_exception_fallback(self):
        class FutureLike:
            def __init__(self, val):
                self.val = val

            def __await__(self):
                yield "suspended_marker"
                return self.val

        async def maybe_suspend(flag, x):
            if flag:
                return await FutureLike(x * 10)
            return x + 1

        # Warm up synchronous path
        for i in range(100):
            self.assertEqual(self._drive(maybe_suspend(False, i)), i + 1)

        # Verify suspending path still suspends properly
        c = maybe_suspend(True, 7)
        self.assertEqual(c.send(None), "suspended_marker")
        with self.assertRaises(StopIteration) as cm:
            c.send(None)
        self.assertEqual(cm.exception.value, 70)

        # Verify exception propagation
        async def bad_div(x, y):
            return x // y

        async def caller(x, y):
            return (await bad_div(x, y)) + 1

        for i in range(1, 100):
            self.assertEqual(self._drive(caller(i * 10, i)), 11)
        with self.assertRaises(ZeroDivisionError):
            self._drive(caller(10, 0))

    def test_slice_compare_span_folding(self):
        def check_str_slices(s, i):
            r1 = s[i:i + 4] == "ABCD"
            r2 = "ABCD" == s[i:i + 4]
            r3 = s[i:i + 4] != "WXYZ"
            r4 = s[0:3] == "HDR"
            r5 = s[-3:] == "END"
            return (r1, r2, r3, r4, r5)

        def check_bytes_slices(b, i):
            r1 = b[i:i + 4] == b"\x01\x02\x03\x04"
            r2 = b"\x01\x02\x03\x04" == b[i:i + 4]
            r3 = b[:3] == b"PK\x03"
            r4 = b[-2:] != b"\xff\xff"
            return (r1, r2, r3, r4)

        for _ in range(120):
            self.assertEqual(
                check_str_slices("HDR_ABCD_END", 4),
                (True, True, True, True, True),
            )
            self.assertEqual(
                check_str_slices("HDR_XXXX_END", 4),
                (False, False, True, True, True),
            )
            self.assertEqual(
                check_bytes_slices(b"PK\x03\x01\x02\x03\x04\x00\x00", 3),
                (True, True, True, True),
            )

        # Loop-level slice compare folding
        items = ["GET /index.html HTTP/1.1", "POST /api HTTP/1.1", "GET /ok HTTP/1.0"] * 40
        count = 0
        for line in items:
            if line[0:4] == "GET " and line[-8:] == "HTTP/1.1":
                count += 1
        self.assertEqual(count, 40)

    def test_super_method_and_init_devirtualization(self):
        class A:
            def __init__(self, a, b):
                self.a = a
                self.b = b

            def calc(self, x):
                return self.a * x + self.b

        class B(A):
            def __init__(self, a, b, c):
                super().__init__(a, b)
                self.c = c

            def calc(self, x):
                return super().calc(x) + self.c

        class C(B):
            def __init__(self, a, b, c, d):
                super().__init__(a, b, c)
                self.d = d

            def calc(self, x):
                return super().calc(x) + self.d

        objs = [C(i, i + 1, 2, 3) for i in range(120)]
        total = 0
        for o in objs:
            total += o.calc(4)
        expected = sum((i * 4 + (i + 1) + 2 + 3) for i in range(120))
        self.assertEqual(total, expected)

        # Dynamic MRO / method mutation invalidation check
        orig_calc = A.calc
        A.calc = lambda self, x: -100
        try:
            self.assertEqual(objs[0].calc(4), -100 + 2 + 3)
        finally:
            A.calc = orig_calc
        self.assertEqual(objs[0].calc(4), 0 * 4 + 1 + 2 + 3)

    def test_contains_op_tuple_and_frozenset_folding(self):
        kw_set = frozenset({"alpha", "beta", "gamma", "delta"})
        int_set = frozenset({10, 20, 30, 1 << 40})
        words = ["alpha", "other", "gamma", "none", "delta"] * 30
        nums = [10, 15, 30, 1 << 40, 1 << 41] * 30

        w_hits = 0
        for w in words:
            if w in ("alpha", "beta", "gamma") and w in kw_set:
                w_hits += 1
        self.assertEqual(w_hits, 60)

        n_hits = 0
        for n in nums:
            if n in (10, 20, 1 << 40) and n in int_set:
                n_hits += 1
        self.assertEqual(n_hits, 60)

    def test_int128_multi_digit_pylong_operations(self):
        # 2-digit PyLongs (30..60 bits) and 3/4-digit products (60..120 bits)
        x = (1 << 45) + 123456789
        y = (1 << 44) + 987654321
        for _ in range(120):
            self.assertEqual((x + y) - y, x)
            self.assertEqual((x - y) + y, x)
            self.assertEqual((x * y) // y, x)
            self.assertEqual((x & y) | (x ^ y), x | y)
            self.assertEqual((x << 10) >> 10, x)
            self.assertTrue(x > y and y < x and x != y and x == x)

        # 2-digit negative boundary (-2^60 requires 3 digits in sign-magnitude)
        neg_max2 = -((1 << 60) - 1)
        for _ in range(120):
            self.assertEqual(neg_max2 & -2, -(1 << 60))
            self.assertEqual(neg_max2 ^ 1, -(1 << 60))
            self.assertEqual((neg_max2 & -2) + (1 << 60), 0)

        # Loop accumulation with 60-bit ints
        vals = [(1 << 38) + i * 1024 for i in range(100)]
        acc = 1 << 40
        for v in vals:
            acc = (acc + v) ^ (v >> 2)
        sys._set_dotnet11_opt(False)
        acc_ref = 1 << 40
        for v in vals:
            acc_ref = (acc_ref + v) ^ (v >> 2)
        self.assertEqual(acc, acc_ref)

    def test_async_no_side_effect_replay_on_exception(self):
        calls = 0

        class BoomAdd:
            def __add__(self, other):
                nonlocal calls
                calls += 1
                raise RuntimeError("add boom")

        async def add_async(x, y):
            return x + y

        for i in range(250):
            self.assertEqual(self._drive(add_async(i, i + 1)), 2 * i + 1)
        with self.assertRaisesRegex(RuntimeError, "add boom"):
            self._drive(add_async(BoomAdd(), 1))
        self.assertEqual(calls, 1)

        prop_calls = 0

        class GoodObj:
            def __init__(self, v):
                self.v = v

        class BoomProp:
            @property
            def v(self):
                nonlocal prop_calls
                prop_calls += 1
                raise RuntimeError("prop boom")

        async def get_v_async(o):
            return o.v + 1

        g = GoodObj(5)
        for _ in range(250):
            self.assertEqual(self._drive(get_v_async(g)), 6)
        with self.assertRaisesRegex(RuntimeError, "prop boom"):
            self._drive(get_v_async(BoomProp()))
        self.assertEqual(prop_calls, 1)

    def test_map_filter_starmap_exact_semantics(self):
        import itertools

        for container in ((1, 2, 3), [1, 2, 3], range(1, 4)):
            seen = []

            def f(x):
                seen.append(x)
                if x == 2:
                    raise ValueError("boom")
                return x * 10

            it = map(f, container)
            with self.assertRaises(ValueError):
                list(it)
            self.assertEqual(seen, [1, 2])
            self.assertEqual(list(it), [30])
            self.assertEqual(seen, [1, 2, 3])

        for container in ((1, 2), [1, 2], range(1, 3)):
            events = []

            class TruthBox:
                def __init__(self, v):
                    self.v = v

                def __bool__(self):
                    events.append(("bool", self.v))
                    return self.v == 1

            def pred(x):
                events.append(("pred", x))
                return TruthBox(x)

            self.assertEqual(list(filter(pred, container)), [1])
            self.assertEqual(
                events,
                [("pred", 1), ("bool", 1), ("pred", 2), ("bool", 2)],
            )

        seen_star = []

        def star_fn(a, b):
            seen_star.append((a, b))
            if a == 2:
                raise ValueError("boom")
            return a + b

        sit = itertools.starmap(star_fn, [(1, 10), (2, 20), (3, 30)])
        with self.assertRaises(ValueError):
            list(sit)
        self.assertEqual(seen_star, [(1, 10), (2, 20)])
        self.assertEqual(list(sit), [33])

    def test_fractions_121bit_and_datamodel_parity(self):
        import ast
        import dataclasses
        from fractions import Fraction
        from math import gcd

        # 121-bit (5-digit) Fraction subtraction
        a = Fraction((1 << 60) - 1, (1 << 60) - 3)
        b = Fraction(-(1 << 60) + 5, (1 << 60) - 7)
        exp_n = a.numerator * b.denominator - b.numerator * a.denominator
        exp_d = a.denominator * b.denominator
        g = gcd(exp_n, exp_d)
        exp_n //= g
        exp_d //= g
        self.assertGreaterEqual(exp_n.bit_length(), 121)

        def sub_frac(x, y):
            return x - y

        for _ in range(250):
            sub_frac(Fraction(3, 5), Fraction(1, 7))
        res = sub_frac(a, b)
        self.assertEqual(res.numerator, exp_n)
        self.assertEqual(res.denominator, exp_d)
        self.assertEqual(res.numerator, int(str(res.numerator)))

        # dataclasses.replace single-arg path
        @dataclasses.dataclass
        class D:
            a: int
            b: int

        d = D(1, 2)
        for _ in range(250):
            r = dataclasses.replace(d)
            self.assertIsInstance(r, D)
            self.assertEqual(r, d)
            self.assertIsNot(r, d)

        # Datamodel __code__ patching and custom __ne__
        @dataclasses.dataclass(frozen=True, order=True)
        class P:
            x: int
            y: int

        p1, p2, p3 = P(1, 2), P(1, 2), P(2, 3)
        for _ in range(250):
            self.assertTrue(p1 == p2)
            self.assertTrue(p1 < p3)
            hash(p1)

        P.__eq__.__code__ = (lambda self, other: False).__code__
        P.__lt__.__code__ = (lambda self, other: False).__code__
        P.__hash__.__code__ = (lambda self: 424242).__code__
        self.assertFalse(p1 == p2)
        self.assertFalse(p1 < p3)
        self.assertEqual(hash(p1), 424242)

        @dataclasses.dataclass
        class Q:
            x: int

            def __ne__(self, other):
                return "custom_ne"

        q1, q2 = Q(1), Q(1)
        for _ in range(250):
            self.assertTrue(q1 == q2)
            self.assertEqual(q1 != q2, "custom_ne")

        # AST lazy iterators and instance _fields override
        tree = ast.parse("x = 1")
        it = ast.iter_child_nodes(tree)
        extra = ast.parse("y = 2").body[0]
        tree.body.append(extra)
        self.assertIn(extra, list(it))

        node = ast.Constant(value=10)
        node.custom_child = ast.Constant(value=99)
        node._fields = ("custom_child",)
        self.assertEqual(list(ast.iter_fields(node)), [("custom_child", node.custom_child)])
        self.assertEqual(list(ast.iter_child_nodes(node)), [node.custom_child])

        # zip(3) after warmed zip(2) must raise ValueError
        def sum_pairs(z):
            s = 0
            for x, y in z:
                s += x + y
            return s

        for _ in range(250):
            self.assertEqual(sum_pairs(zip([1, 2], [3, 4])), 10)
        with self.assertRaises(ValueError):
            sum_pairs(zip([1, 2], [3, 4], [5, 6]))

        # Dataclass equality must observe mutations to later fields by earlier __eq__ callbacks
        @dataclasses.dataclass
        class CallbackPair:
            x: object
            y: int

        class Mutator:
            def __init__(self, target):
                self.target = target

            def __eq__(self, other):
                self.target.y = 0
                return True

        # Warm on primitives first, then compare with a mutating callback field
        w1, w2 = CallbackPair(1, 0), CallbackPair(1, 0)
        for _ in range(250):
            self.assertTrue(w1 == w2)
        right = CallbackPair(0, 1)
        left = CallbackPair(Mutator(right), 0)
        self.assertTrue(left == right)
        self.assertEqual(right.y, 0)


if __name__ == "__main__":
    unittest.main()
