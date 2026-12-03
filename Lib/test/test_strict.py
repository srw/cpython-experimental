import types
import unittest
from strict import strict, struct, strict_mode, strict_module


@struct
class Point3D:
    x: float
    y: float
    z: float

    @strict
    def norm_sq(self) -> float:
        return self.x * self.x + self.y * self.y + self.z * self.z

    @strict
    def translate(self, dx: float, dy: float, dz: float) -> None:
        self.x += dx
        self.y += dy
        self.z += dz


@struct
class CounterItem:
    label: str
    count: int
    active: bool


@strict
def add_ints(a: int, b: int) -> int:
    return a + b


@strict
def scale_float(x: float, factor: float) -> float:
    return x * factor


@strict
def range_unused_var(n: int) -> int:
    total = 0
    for _ in range(n):
        total += 3
    return total


@strict
def range_used_var(n: int) -> int:
    acc = 0
    for i in range(n):
        acc += (i * 3 + 7) // 2 - (i % 5)
    return acc


@strict
def range_list_comp(n: int) -> int:
    lst = [i * 2 for i in range(n)]
    total = 0
    for x in lst:
        total += x
    return total


@strict
def range_dict_store(n: int) -> int:
    d = {}
    for i in range(n):
        d[i] = i * 3
    total = 0
    for k in range(n):
        total += d[k]
    return total


@strict
def sum_list_strict(items: list) -> int:
    total = 0
    for x in items:
        total += x
    return total


@strict
def lookup_dict_strict(d: dict, key: str) -> int:
    return d[key]


@strict
def make_list_strict(x: int, y: int) -> list:
    return [x, y]


@strict
def make_dict_strict(k: str, v: int) -> dict:
    return {k: v}


class StrictTests(unittest.TestCase):

    def test_strict_function_valid_and_invalid_args(self):
        self.assertEqual(add_ints(10, 20), 30)
        self.assertAlmostEqual(scale_float(2.5, 4.0), 10.0)

        with self.assertRaises(TypeError):
            add_ints("10", 20)
        with self.assertRaises(TypeError):
            add_ints(10, 20.0)
        # bool is a subclass of int in Python, but @strict enforces exact int
        with self.assertRaises(TypeError):
            add_ints(True, 1)
        # int is rejected when exact float is annotated
        with self.assertRaises(TypeError):
            scale_float(2, 4.0)

    def test_strict_return_type_enforcement(self):
        @strict
        def bad_return(x: int) -> int:
            return "not_an_int"

        with self.assertRaises(TypeError):
            bad_return(5)

    def test_strict_container_tags_zero_wrapper(self):
        # Verify list (tag 6) and dict (tag 7) use C-level __strict_sig__ without wrapper
        self.assertIsNotNone(getattr(sum_list_strict, "__strict_sig__", None))
        self.assertIs(sum_list_strict.__strict_unwrapped__, sum_list_strict)
        self.assertIsNotNone(getattr(lookup_dict_strict, "__strict_sig__", None))
        self.assertIsNotNone(getattr(make_list_strict, "__strict_sig__", None))
        self.assertIsNotNone(getattr(make_dict_strict, "__strict_sig__", None))

        self.assertEqual(sum_list_strict([1, 2, 3, 4]), 10)
        self.assertEqual(lookup_dict_strict({"a": 42}, "a"), 42)
        self.assertEqual(make_list_strict(7, 8), [7, 8])
        self.assertEqual(make_dict_strict("k", 99), {"k": 99})

        with self.assertRaises(TypeError):
            sum_list_strict((1, 2, 3))
        with self.assertRaises(TypeError):
            lookup_dict_strict([1, 2], "a")

        @strict
        def bad_list_return(x: int) -> list:
            return (x,)

        @strict
        def bad_dict_return(x: int) -> dict:
            return [x]

        with self.assertRaises(TypeError):
            bad_list_return(1)
        with self.assertRaises(TypeError):
            bad_dict_return(1)

    def test_struct_slots_and_c_descriptor_enforcement(self):
        p = Point3D(1.0, 2.0, 3.0)
        self.assertFalse(hasattr(p, "__dict__"))
        self.assertAlmostEqual(p.norm_sq(), 14.0)

        p.translate(0.5, -1.0, 2.0)
        self.assertEqual((p.x, p.y, p.z), (1.5, 1.0, 5.0))

        with self.assertRaises(TypeError):
            Point3D("bad", 2.0, 3.0)
        with self.assertRaises(TypeError):
            p.x = "bad"
        with self.assertRaises(TypeError):
            p.x = 1  # exact float required

        with self.assertRaises(AttributeError):
            p.extra_attr = 1.0

        # Immutable type check
        with self.assertRaises(TypeError):
            Point3D.new_method = lambda self: None

        item = CounterItem("bolts", 42, True)
        self.assertEqual(item.label, "bolts")
        self.assertEqual(item.count, 42)
        self.assertIs(item.active, True)
        with self.assertRaises(TypeError):
            item.count = False
        with self.assertRaises(TypeError):
            item.active = 1

    def test_tier2_range_loops_and_containers(self):
        # Run enough iterations to trigger Tier 2 / JIT trace compilation
        self.assertEqual(range_unused_var(5000), 15000)
        expected_used = sum((i * 3 + 7) // 2 - (i % 5) for i in range(5000))
        self.assertEqual(range_used_var(5000), expected_used)
        self.assertEqual(range_list_comp(2000), sum(i * 2 for i in range(2000)))
        self.assertEqual(range_dict_store(1500), sum(i * 3 for i in range(1500)))

    def test_strict_module_and_mode(self):
        mod = types.ModuleType("dummy_legacy_mod")
        exec(
            "def compute(x: int, y: int) -> int:\n"
            "    return x + y\n",
            mod.__dict__,
        )
        strict_module(mod)
        self.assertEqual(mod.compute(3, 4), 7)
        with self.assertRaises(TypeError):
            mod.compute("3", 4)

        with strict_mode(require_annotations=False):
            self.assertEqual(mod.compute(5, 6), 11)

    def test_nested_struct_and_typed_containers(self):
        @struct
        class Inner:
            x: int
            y: float

        @struct
        class Outer:
            inner: Inner
            nums: list[int]
            weights: list[float]
            counts: dict[str, int]
            scores: dict[str, float]

        inn = Inner(10, 2.5)
        out = Outer(inn, [1, 2, 3], [0.5, 1.5], {"a": 7}, {"b": 3.5})
        self.assertEqual(out.inner.x, 10)
        self.assertEqual(out.inner.y, 2.5)

        with self.assertRaises(TypeError):
            Outer("not_inner", [1], [0.5], {"a": 1}, {"b": 1.0})
        with self.assertRaises(TypeError):
            Outer(inn, [1, "bad"], [0.5], {"a": 1}, {"b": 1.0})
        with self.assertRaises(TypeError):
            Outer(inn, [1], [0.5, 1], {"a": 1}, {"b": 1.0})
        with self.assertRaises(TypeError):
            Outer(inn, [1], [0.5], {"a": "bad"}, {"b": 1.0})
        with self.assertRaises(TypeError):
            Outer(inn, [1], [0.5], {"a": 1}, {"b": 1})

        @strict
        def sum_nested(o: Outer, n: int) -> float:
            total = 0.0
            for _ in range(n):
                total = total + o.inner.y + float(o.inner.x)
            return total

        self.assertEqual(sum_nested(out, 200), 200 * 12.5)

    def test_optional_union_tuple_set_and_struct_inheritance(self):
        from typing import Optional

        @struct
        class Entity:
            id: int
            label: Optional[str]

        @struct
        class SpatialNode(Entity):
            x: float
            y: float
            tag_id: int | None
            coords: tuple[int, ...]
            neighbors: set[int]

        node = SpatialNode(1, None, 2.5, -1.5, 42, (10, 20, 30), {1, 2, 3})
        self.assertFalse(hasattr(node, "__dict__"))
        self.assertEqual(node.id, 1)
        self.assertIsNone(node.label)
        self.assertEqual((node.x, node.y), (2.5, -1.5))
        self.assertEqual(node.tag_id, 42)
        self.assertEqual(node.coords, (10, 20, 30))
        self.assertEqual(node.neighbors, {1, 2, 3})

        # Valid Optional transitions (value <-> None)
        node.label = "sensor-alpha"
        self.assertEqual(node.label, "sensor-alpha")
        node.label = None
        self.assertIsNone(node.label)

        node.tag_id = None
        self.assertIsNone(node.tag_id)
        node.tag_id = 99
        self.assertEqual(node.tag_id, 99)

        # Invalid Optional assignments
        with self.assertRaises(TypeError):
            node.label = 123
        with self.assertRaises(TypeError):
            node.tag_id = "bad"
        with self.assertRaises(TypeError):
            node.tag_id = True  # bool rejected for int | None

        # Invalid tuple[int, ...] and set[int] assignments
        with self.assertRaises(TypeError):
            node.coords = [10, 20]
        with self.assertRaises(TypeError):
            node.coords = (10, "bad")
        with self.assertRaises(TypeError):
            node.neighbors = [1, 2]
        with self.assertRaises(TypeError):
            node.neighbors = {1, "bad"}

        @strict
        def maybe_scale(val: int | None, factor: int) -> Optional[int]:
            if val is None:
                return None
            return val * factor

        self.assertIsNone(maybe_scale(None, 5))
        self.assertEqual(maybe_scale(7, 5), 35)
        with self.assertRaises(TypeError):
            maybe_scale("bad", 5)

        @strict
        def sum_tuple_and_set(coords: tuple[int, ...], tags: set[int]) -> int:
            total = 0
            for c in coords:
                total += c
            for t in tags:
                total += t
            return total

        self.assertEqual(sum_tuple_and_set((1, 2, 3), {10, 20}), 36)
        with self.assertRaises(TypeError):
            sum_tuple_and_set((1, "2"), {10})
        with self.assertRaises(TypeError):
            sum_tuple_and_set((1, 2), {10, "20"})

        @struct
        class BaseRec:
            rec_id: int
            bucket: int

        @struct
        class MetricRec(BaseRec):
            weight: float
            qty: int

        @strict
        def multi_expr_init_loop(n: int) -> float:
            total = 0.0
            for i in range(n):
                rec = MetricRec(i, i & 7, 1.25, i & 15)
                total = total + rec.weight * rec.qty + rec.bucket
            return total

        expected_rec = sum(1.25 * (i & 15) + (i & 7) for i in range(2500))
        self.assertEqual(multi_expr_init_loop(2500), expected_rec)

    def test_strict_return_contract_and_caller_enforcement(self):
        @strict
        def add_any(x) -> int:
            return x + x

        self.assertEqual(add_any(3), 6)
        with self.assertRaises(TypeError):
            add_any("a")

        @strict
        def pow_ints(x: int, y: int) -> int:
            return x ** y

        self.assertEqual(pow_ints(2, 3), 8)
        with self.assertRaises(TypeError):
            pow_ints(2, -1)

        @strict
        def div_ints(x: int, y: int) -> int:
            return x / y

        with self.assertRaises(TypeError):
            div_ints(4, 2)

        @strict
        def strict_callee(x: int) -> int:
            return x + 1

        @strict
        def strict_caller(x):
            return strict_callee(x)

        self.assertEqual(strict_caller(5), 6)
        with self.assertRaises(TypeError):
            strict_caller("bad")

        @strict
        def reassign_local(x: int) -> int:
            y = x
            y = "not_int"
            return y

        with self.assertRaises(TypeError):
            reassign_local(1)

        # dict[str, int] and dict[int, float] validate both keys and values on assignment
        @struct
        class DictBox:
            str_to_int: dict[str, int]
            int_to_float: dict[int, float]

        box = DictBox({"a": 1}, {1: 2.5})
        self.assertEqual(box.str_to_int, {"a": 1})
        self.assertEqual(box.int_to_float, {1: 2.5})
        with self.assertRaises(TypeError):
            DictBox({3: 4}, {1: 2.5})
        with self.assertRaises(TypeError):
            box.str_to_int = {3: 4}
        with self.assertRaises(TypeError):
            box.int_to_float = {"bad": 2.5}
        with self.assertRaises(TypeError):
            box.int_to_float = {True: 2.5}

    def test_strict_shared_code_isolation(self):
        def make_fn():
            def f(x: int) -> int:
                return x
            return f

        f1 = make_fn()
        f2 = make_fn()
        f1 = strict(f1)
        self.assertEqual(f1(7), 7)
        with self.assertRaises(TypeError):
            f1("bad")
        # Sibling closure sharing original code object remains undecorated
        self.assertEqual(f2("bad"), "bad")

    def test_warmed_plain_setter_respects_struct_slot_types(self):
        def set_x(p, v):
            p.x = v

        p = Point3D(1.0, 2.0, 3.0)
        for i in range(250):
            set_x(p, float(i))
        with self.assertRaises(TypeError):
            set_x(p, "not_a_float")
        self.assertEqual(p.x, 249.0)

        # Warmed positional constructor still enforces slot types
        for i in range(250):
            q = Point3D(float(i), 1.0, 2.0)
            self.assertEqual(q.x, float(i))
        with self.assertRaises(TypeError):
            Point3D("bad", 1.0, 2.0)


if __name__ == "__main__":
    unittest.main()
