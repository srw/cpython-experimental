#include "Python.h"

#include "opcode.h"

#include "pycore_bytesobject.h"   // _PyBytes_Concat
#include "pycore_call.h"          // _Py_METH_CALL_FLAGS
#include "pycore_code.h"
#include "pycore_critical_section.h"
#include "pycore_descrobject.h"   // _PyMethodWrapper_Type
#include "pycore_dict.h"          // DICT_KEYS_UNICODE
#include "pycore_freelist.h"      // _Py_FREELIST_POP
#include "pycore_function.h"      // _PyFunction_GetVersionForCurrentState()
#include "pycore_interpframe.h"   // FRAME_SPECIALS_SIZE
#include "pycore_lazyimportobject.h" // PyLazyImport_CheckExact
#include "pycore_list.h"          // _PyListIterObject, _PyList_Concat
#include "pycore_tuple.h"         // _PyTuple_Concat
#include "pycore_long.h"          // _PyLong_IsNonNegativeCompact()
#include "pycore_moduleobject.h"
#include "pycore_object.h"
#include "pycore_opcode_metadata.h" // _PyOpcode_Caches
#include "pycore_uop_metadata.h"    // _PyOpcode_uop_name
#include "pycore_uop_ids.h"       // MAX_UOP_ID
#include "pycore_opcode_utils.h"  // RESUME_AT_FUNC_START
#include "pycore_pylifecycle.h"   // _PyOS_URandomNonblock()
#include "pycore_runtime.h"       // _Py_ID()
#include "pycore_unicodeobject.h" // _PyUnicodeASCIIIter_Type

#include <stdlib.h> // rand()

/* For guidance on adding or extending families of instructions see
 * InternalDocs/interpreter.md `Specialization` section.
 */

#if Py_STATS
#define SPECIALIZATION_FAIL(opcode, kind) \
do { \
    PyStats *s = _PyStats_GET(); \
    if (s) { \
        int _kind = (kind); \
        assert(_kind < SPECIALIZATION_FAILURE_KINDS); \
        s->opcode_stats[opcode].specialization.failure_kinds[_kind]++; \
    } \
} while (0)
#else
#  define SPECIALIZATION_FAIL(opcode, kind) ((void)0)
#endif  // Py_STATS

static void
fixup_getiter(_Py_CODEUNIT *instruction, int flags)
{
    // Compiler can't know if types.coroutine() will be called,
    // so fix up here
    if (instruction->op.arg) {
        if (flags & (CO_COROUTINE | CO_ITERABLE_COROUTINE)) {
            instruction->op.arg = GET_ITER_YIELD_FROM_NO_CHECK;
        }
        else {
            instruction->op.arg = GET_ITER_YIELD_FROM_CORO_CHECK;
        }
    }
}

// Initialize warmup counters and optimize instructions. This cannot fail.
void
_PyCode_Quicken(_Py_CODEUNIT *instructions, Py_ssize_t size, int enable_counters, int flags)
{
    #if ENABLE_SPECIALIZATION
    _Py_BackoffCounter jump_counter, adaptive_counter, resume_counter;
    if (enable_counters) {
        PyThreadState *tstate = _PyThreadState_GET();
        PyInterpreterState *interp = tstate->interp;
        jump_counter = initial_jump_backoff_counter(&interp->opt_config);
        adaptive_counter = adaptive_counter_warmup();
        resume_counter = initial_resume_backoff_counter(&interp->opt_config);
    }
    else {
        jump_counter = initial_unreachable_backoff_counter();
        adaptive_counter = initial_unreachable_backoff_counter();
        resume_counter = initial_unreachable_backoff_counter();
    }
    int opcode = 0;
    int oparg = 0;
    /* The last code unit cannot have a cache, so we don't need to check it */
    for (Py_ssize_t i = 0; i < size-1; i++) {
        opcode = instructions[i].op.code;
        int caches = _PyOpcode_Caches[opcode];
        oparg = (oparg << 8) | instructions[i].op.arg;
        if (opcode == GET_ITER) {
            fixup_getiter(&instructions[i], flags);
        }
        if (caches) {
            // The initial value depends on the opcode
            switch (opcode) {
                case JUMP_BACKWARD:
                    instructions[i + 1].counter = jump_counter;
                    break;
                case RESUME:
                    instructions[i + 1].counter = resume_counter;
                    break;
                case POP_JUMP_IF_FALSE:
                case POP_JUMP_IF_TRUE:
                case POP_JUMP_IF_NONE:
                case POP_JUMP_IF_NOT_NONE:
                    instructions[i + 1].cache = 0x5555;  // Alternating 0, 1 bits
                    break;
                default:
                    instructions[i + 1].counter = adaptive_counter;
                    break;
            }
            i += caches;
        }
        if (opcode != EXTENDED_ARG) {
            oparg = 0;
        }
    }
    #else
    for (Py_ssize_t i = 0; i < size-1; i++) {
        int opcode = instructions[i].op.code;
        if (opcode == GET_ITER) {
            fixup_getiter(&instructions[i], flags);
        }
        i += _PyOpcode_Caches[opcode];
    }
    #endif /* ENABLE_SPECIALIZATION */
}

#define SIMPLE_FUNCTION 0

/* Common */

#define SPEC_FAIL_OTHER 0
#define SPEC_FAIL_NO_DICT 1
#define SPEC_FAIL_OVERRIDDEN 2
#define SPEC_FAIL_OUT_OF_VERSIONS 3
#define SPEC_FAIL_OUT_OF_RANGE 4
#define SPEC_FAIL_EXPECTED_ERROR 5
#define SPEC_FAIL_WRONG_NUMBER_ARGUMENTS 6
#define SPEC_FAIL_CODE_COMPLEX_PARAMETERS 7
#define SPEC_FAIL_CODE_NOT_OPTIMIZED 8


#define SPEC_FAIL_LOAD_GLOBAL_NON_DICT 17
#define SPEC_FAIL_LOAD_GLOBAL_NON_STRING_OR_SPLIT 18

/* Super */

#define SPEC_FAIL_SUPER_BAD_CLASS 9
#define SPEC_FAIL_SUPER_SHADOWED 10

/* Attributes */

#define SPEC_FAIL_ATTR_OVERRIDING_DESCRIPTOR 9
#define SPEC_FAIL_ATTR_NON_OVERRIDING_DESCRIPTOR 10
#define SPEC_FAIL_ATTR_NOT_DESCRIPTOR 11
#define SPEC_FAIL_ATTR_METHOD 12
#define SPEC_FAIL_ATTR_MUTABLE_CLASS 13
#define SPEC_FAIL_ATTR_PROPERTY 14
#define SPEC_FAIL_ATTR_NON_OBJECT_SLOT 15
#define SPEC_FAIL_ATTR_READ_ONLY 16
#define SPEC_FAIL_ATTR_AUDITED_SLOT 17
#define SPEC_FAIL_ATTR_NOT_MANAGED_DICT 18
#define SPEC_FAIL_ATTR_NON_STRING 19
#define SPEC_FAIL_ATTR_MODULE_ATTR_NOT_FOUND 20
#define SPEC_FAIL_ATTR_SHADOWED 21
#define SPEC_FAIL_ATTR_BUILTIN_CLASS_METHOD 22
#define SPEC_FAIL_ATTR_CLASS_METHOD_OBJ 23
#define SPEC_FAIL_ATTR_OBJECT_SLOT 24
#define SPEC_FAIL_ATTR_MODULE_LAZY_VALUE 25

#define SPEC_FAIL_ATTR_INSTANCE_ATTRIBUTE 26
#define SPEC_FAIL_ATTR_METACLASS_ATTRIBUTE 27
#define SPEC_FAIL_ATTR_PROPERTY_NOT_PY_FUNCTION 28
#define SPEC_FAIL_ATTR_NOT_IN_KEYS 29
#define SPEC_FAIL_ATTR_NOT_IN_DICT 30
#define SPEC_FAIL_ATTR_CLASS_ATTR_SIMPLE 31
#define SPEC_FAIL_ATTR_CLASS_ATTR_DESCRIPTOR 32
#define SPEC_FAIL_ATTR_BUILTIN_CLASS_METHOD_OBJ 33
#define SPEC_FAIL_ATTR_METACLASS_OVERRIDDEN 34
#define SPEC_FAIL_ATTR_SPLIT_DICT 35
#define SPEC_FAIL_ATTR_DESCR_NOT_DEFERRED 36
#define SPEC_FAIL_ATTR_SLOT_AFTER_ITEMS 37

/* Binary subscr and store subscr */

#define SPEC_FAIL_SUBSCR_ARRAY_INT 9
#define SPEC_FAIL_SUBSCR_ARRAY_SLICE 10
#define SPEC_FAIL_SUBSCR_LIST_SLICE 11
#define SPEC_FAIL_SUBSCR_BUFFER_INT 12
#define SPEC_FAIL_SUBSCR_BUFFER_SLICE 13

/* Store subscr */
#define SPEC_FAIL_SUBSCR_BYTEARRAY_INT 18
#define SPEC_FAIL_SUBSCR_BYTEARRAY_SLICE 19
#define SPEC_FAIL_SUBSCR_PY_SIMPLE 20
#define SPEC_FAIL_SUBSCR_PY_OTHER 21
#define SPEC_FAIL_SUBSCR_DICT_SUBCLASS_NO_OVERRIDE 22
#define SPEC_FAIL_SUBSCR_NOT_HEAP_TYPE 23

/* Binary op */

#define SPEC_FAIL_BINARY_OP_ADD_DIFFERENT_TYPES          9
#define SPEC_FAIL_BINARY_OP_ADD_OTHER                   10
#define SPEC_FAIL_BINARY_OP_AND_DIFFERENT_TYPES         11
#define SPEC_FAIL_BINARY_OP_AND_INT                     12
#define SPEC_FAIL_BINARY_OP_AND_OTHER                   13
#define SPEC_FAIL_BINARY_OP_FLOOR_DIVIDE                14
#define SPEC_FAIL_BINARY_OP_LSHIFT                      15
#define SPEC_FAIL_BINARY_OP_MATRIX_MULTIPLY             16
#define SPEC_FAIL_BINARY_OP_MULTIPLY_DIFFERENT_TYPES    17
#define SPEC_FAIL_BINARY_OP_MULTIPLY_OTHER              18
#define SPEC_FAIL_BINARY_OP_OR                          19
#define SPEC_FAIL_BINARY_OP_POWER                       20
#define SPEC_FAIL_BINARY_OP_REMAINDER                   21
#define SPEC_FAIL_BINARY_OP_RSHIFT                      22
#define SPEC_FAIL_BINARY_OP_SUBTRACT_DIFFERENT_TYPES    23
#define SPEC_FAIL_BINARY_OP_SUBTRACT_OTHER              24
#define SPEC_FAIL_BINARY_OP_TRUE_DIVIDE_DIFFERENT_TYPES 25
#define SPEC_FAIL_BINARY_OP_TRUE_DIVIDE_FLOAT           26
#define SPEC_FAIL_BINARY_OP_TRUE_DIVIDE_OTHER           27
#define SPEC_FAIL_BINARY_OP_XOR                         28
#define SPEC_FAIL_BINARY_OP_OR_INT                      29
#define SPEC_FAIL_BINARY_OP_OR_DIFFERENT_TYPES          30
#define SPEC_FAIL_BINARY_OP_XOR_INT                     31
#define SPEC_FAIL_BINARY_OP_XOR_DIFFERENT_TYPES         32
#define SPEC_FAIL_BINARY_OP_SUBSCR                      33
#define SPEC_FAIL_BINARY_OP_SUBSCR_LIST_SLICE           34
#define SPEC_FAIL_BINARY_OP_SUBSCR_TUPLE_SLICE          35
#define SPEC_FAIL_BINARY_OP_SUBSCR_STRING_SLICE         36
#define SPEC_FAIL_BINARY_OP_SUBSCR_NOT_HEAP_TYPE        37
#define SPEC_FAIL_BINARY_OP_SUBSCR_OTHER_SLICE          38
#define SPEC_FAIL_BINARY_OP_SUBSCR_MAPPINGPROXY         39
#define SPEC_FAIL_BINARY_OP_SUBSCR_RE_MATCH             40
#define SPEC_FAIL_BINARY_OP_SUBSCR_ARRAY                41
#define SPEC_FAIL_BINARY_OP_SUBSCR_DEQUE                42
#define SPEC_FAIL_BINARY_OP_SUBSCR_ENUMDICT             43
#define SPEC_FAIL_BINARY_OP_SUBSCR_STACKSUMMARY         44
#define SPEC_FAIL_BINARY_OP_SUBSCR_DEFAULTDICT          45
#define SPEC_FAIL_BINARY_OP_SUBSCR_COUNTER              46
#define SPEC_FAIL_BINARY_OP_SUBSCR_ORDEREDDICT          47
#define SPEC_FAIL_BINARY_OP_SUBSCR_BYTES                48
#define SPEC_FAIL_BINARY_OP_SUBSCR_STRUCTTIME           49
#define SPEC_FAIL_BINARY_OP_SUBSCR_RANGE                50

/* Calls */

#define SPEC_FAIL_CALL_INSTANCE_METHOD 11
#define SPEC_FAIL_CALL_CMETHOD 12
#define SPEC_FAIL_CALL_CFUNC_VARARGS 13
#define SPEC_FAIL_CALL_CFUNC_VARARGS_KEYWORDS 14
#define SPEC_FAIL_CALL_CFUNC_NOARGS 15
#define SPEC_FAIL_CALL_CFUNC_METHOD_FASTCALL_KEYWORDS 16
#define SPEC_FAIL_CALL_METH_DESCR_VARARGS 17
#define SPEC_FAIL_CALL_METH_DESCR_VARARGS_KEYWORDS 18
#define SPEC_FAIL_CALL_METH_DESCR_METHOD_FASTCALL_KEYWORDS 19
#define SPEC_FAIL_CALL_BAD_CALL_FLAGS 20
#define SPEC_FAIL_CALL_INIT_NOT_PYTHON 21
#define SPEC_FAIL_CALL_PEP_523 22
#define SPEC_FAIL_CALL_BOUND_METHOD 23
#define SPEC_FAIL_CALL_VECTORCALL 24
#define SPEC_FAIL_CALL_CLASS_MUTABLE 26
#define SPEC_FAIL_CALL_METHOD_WRAPPER 28
#define SPEC_FAIL_CALL_OPERATOR_WRAPPER 29
#define SPEC_FAIL_CALL_INIT_NOT_SIMPLE 30
#define SPEC_FAIL_CALL_METACLASS 31
#define SPEC_FAIL_CALL_INIT_NOT_INLINE_VALUES 32

/* COMPARE_OP */
#define SPEC_FAIL_COMPARE_OP_DIFFERENT_TYPES 12
#define SPEC_FAIL_COMPARE_OP_STRING 13
#define SPEC_FAIL_COMPARE_OP_BIG_INT 14
#define SPEC_FAIL_COMPARE_OP_BYTES 15
#define SPEC_FAIL_COMPARE_OP_TUPLE 16
#define SPEC_FAIL_COMPARE_OP_LIST 17
#define SPEC_FAIL_COMPARE_OP_SET 18
#define SPEC_FAIL_COMPARE_OP_BOOL 19
#define SPEC_FAIL_COMPARE_OP_BASEOBJECT 20
#define SPEC_FAIL_COMPARE_OP_FLOAT_LONG 21
#define SPEC_FAIL_COMPARE_OP_LONG_FLOAT 22

/* FOR_ITER and SEND */
#define SPEC_FAIL_ITER_GENERATOR 10
#define SPEC_FAIL_ITER_COROUTINE 11
#define SPEC_FAIL_ITER_ASYNC_GENERATOR 12
#define SPEC_FAIL_ITER_LIST 13
#define SPEC_FAIL_ITER_TUPLE 14
#define SPEC_FAIL_ITER_SET 15
#define SPEC_FAIL_ITER_STRING 16
#define SPEC_FAIL_ITER_BYTES 17
#define SPEC_FAIL_ITER_RANGE 18
#define SPEC_FAIL_ITER_ITERTOOLS 19
#define SPEC_FAIL_ITER_DICT_KEYS 20
#define SPEC_FAIL_ITER_DICT_ITEMS 21
#define SPEC_FAIL_ITER_DICT_VALUES 22
#define SPEC_FAIL_ITER_ENUMERATE 23
#define SPEC_FAIL_ITER_MAP 24
#define SPEC_FAIL_ITER_ZIP 25
#define SPEC_FAIL_ITER_SEQ_ITER 26
#define SPEC_FAIL_ITER_REVERSED_LIST 27
#define SPEC_FAIL_ITER_CALLABLE 28
#define SPEC_FAIL_ITER_ASCII_STRING 29
#define SPEC_FAIL_ITER_ASYNC_GENERATOR_SEND 30
#define SPEC_FAIL_ITER_SELF 31

// UNPACK_SEQUENCE

#define SPEC_FAIL_UNPACK_SEQUENCE_ITERATOR 9
#define SPEC_FAIL_UNPACK_SEQUENCE_SEQUENCE 10

// TO_BOOL
#define SPEC_FAIL_TO_BOOL_BYTEARRAY    9
#define SPEC_FAIL_TO_BOOL_BYTES       10
#define SPEC_FAIL_TO_BOOL_DICT        11
#define SPEC_FAIL_TO_BOOL_FLOAT       12
#define SPEC_FAIL_TO_BOOL_MAPPING     13
#define SPEC_FAIL_TO_BOOL_MEMORY_VIEW 14
#define SPEC_FAIL_TO_BOOL_NUMBER      15
#define SPEC_FAIL_TO_BOOL_SEQUENCE    16
#define SPEC_FAIL_TO_BOOL_SET         17
#define SPEC_FAIL_TO_BOOL_TUPLE       18

// CONTAINS_OP
#define SPEC_FAIL_CONTAINS_OP_STR        9
#define SPEC_FAIL_CONTAINS_OP_TUPLE      10
#define SPEC_FAIL_CONTAINS_OP_LIST       11
#define SPEC_FAIL_CONTAINS_OP_USER_CLASS 12

static inline int
set_opcode(_Py_CODEUNIT *instr, uint8_t opcode)
{
#ifdef Py_GIL_DISABLED
    uint8_t old_op = _Py_atomic_load_uint8_relaxed(&instr->op.code);
    if (old_op >= MIN_INSTRUMENTED_OPCODE) {
        /* Lost race with instrumentation */
        return 0;
    }
    if (!_Py_atomic_compare_exchange_uint8(&instr->op.code, &old_op, opcode)) {
        /* Lost race with instrumentation */
        assert(old_op >= MIN_INSTRUMENTED_OPCODE);
        return 0;
    }
    return 1;
#else
    instr->op.code = opcode;
    return 1;
#endif
}

static inline void
set_counter(_Py_BackoffCounter *counter, _Py_BackoffCounter value)
{
    FT_ATOMIC_STORE_UINT16_RELAXED(counter->value_and_backoff,
                                   value.value_and_backoff);
}

static inline _Py_BackoffCounter
load_counter(_Py_BackoffCounter *counter)
{
    _Py_BackoffCounter result = {
        .value_and_backoff =
            FT_ATOMIC_LOAD_UINT16_RELAXED(counter->value_and_backoff)};
    return result;
}

static inline void
specialize(_Py_CODEUNIT *instr, uint8_t specialized_opcode)
{
    assert(!PyErr_Occurred());
    if (!set_opcode(instr, specialized_opcode)) {
        STAT_INC(_PyOpcode_Deopt[specialized_opcode], failure);
        SPECIALIZATION_FAIL(_PyOpcode_Deopt[specialized_opcode],
                            SPEC_FAIL_OTHER);
        return;
    }
    STAT_INC(_PyOpcode_Deopt[specialized_opcode], success);
    set_counter((_Py_BackoffCounter *)instr + 1, adaptive_counter_cooldown());
}

static inline void
unspecialize(_Py_CODEUNIT *instr)
{
    assert(!PyErr_Occurred());
    uint8_t opcode = FT_ATOMIC_LOAD_UINT8_RELAXED(instr->op.code);
    uint8_t generic_opcode = _PyOpcode_Deopt[opcode];
    STAT_INC(generic_opcode, failure);
    if (!set_opcode(instr, generic_opcode)) {
        SPECIALIZATION_FAIL(generic_opcode, SPEC_FAIL_OTHER);
        return;
    }
    _Py_BackoffCounter *counter = (_Py_BackoffCounter *)instr + 1;
    _Py_BackoffCounter cur = load_counter(counter);
    set_counter(counter, adaptive_counter_backoff(cur));
}

static int function_kind(PyCodeObject *code);
static bool function_check_args(PyObject *o, int expected_argcount, int opcode);
static uint32_t function_get_version(PyObject *o, int opcode);

#ifdef Py_GIL_DISABLED
static void
maybe_enable_deferred_ref_count(PyObject *op)
{
    if (!_Py_IsOwnedByCurrentThread(op) && _PyObject_GC_IS_TRACKED(op)) {
        // For module level variables that are heavily used from multiple
        // threads, deferred reference counting provides good scaling
        // benefits.  The downside is that the object will only be deallocated
        // by a GC run.
        PyUnstable_Object_EnableDeferredRefcount(op);
    }
}
#endif


static int
specialize_module_load_attr_lock_held(PyDictObject *dict, _Py_CODEUNIT *instr, PyObject *name)
{
    _PyAttrCache *cache = (_PyAttrCache *)(instr + 1);
    if (dict->ma_keys->dk_kind != DICT_KEYS_UNICODE) {
        SPECIALIZATION_FAIL(LOAD_ATTR, SPEC_FAIL_ATTR_NON_STRING);
        return -1;
    }
    PyObject *value;
    Py_ssize_t index = _PyDict_LookupIndexAndValue(dict, name, &value);
    if (value != NULL && PyLazyImport_CheckExact(value)) {
        SPECIALIZATION_FAIL(LOAD_ATTR, SPEC_FAIL_ATTR_MODULE_LAZY_VALUE);
        return -1;
    }
    assert(index != DKIX_ERROR);
    if (index != (uint16_t)index) {
        SPECIALIZATION_FAIL(LOAD_ATTR,
                            index == DKIX_EMPTY ?
                            SPEC_FAIL_ATTR_MODULE_ATTR_NOT_FOUND :
                            SPEC_FAIL_OUT_OF_RANGE);
        return -1;
    }
    uint32_t keys_version = _PyDict_GetKeysVersionForCurrentState(
            _PyInterpreterState_GET(), dict);
    if (keys_version == 0) {
        SPECIALIZATION_FAIL(LOAD_ATTR, SPEC_FAIL_OUT_OF_VERSIONS);
        return -1;
    }
#ifdef Py_GIL_DISABLED
    maybe_enable_deferred_ref_count(value);
#endif
    write_u32(cache->version, keys_version);
    cache->index = (uint16_t)index;
    specialize(instr, LOAD_ATTR_MODULE);
    return 0;
}

static int
specialize_module_load_attr(
    PyObject *owner, _Py_CODEUNIT *instr, PyObject *name)
{
    PyModuleObject *m = (PyModuleObject *)owner;
    assert((Py_TYPE(owner)->tp_flags & Py_TPFLAGS_MANAGED_DICT) == 0);
    PyDictObject *dict = (PyDictObject *)m->md_dict;
    if (dict == NULL) {
        SPECIALIZATION_FAIL(LOAD_ATTR, SPEC_FAIL_NO_DICT);
        return -1;
    }
    int result;
    Py_BEGIN_CRITICAL_SECTION(dict);
    result = specialize_module_load_attr_lock_held(dict, instr, name);
    Py_END_CRITICAL_SECTION();
    return result;
}

/* Attribute specialization */

Py_NO_INLINE void
_Py_Specialize_LoadSuperAttr(_PyStackRef global_super_st, _PyStackRef cls_st, _Py_CODEUNIT *instr, int load_method) {
    PyObject *global_super = PyStackRef_AsPyObjectBorrow(global_super_st);
    PyObject *cls = PyStackRef_AsPyObjectBorrow(cls_st);

    assert(ENABLE_SPECIALIZATION);
    assert(_PyOpcode_Caches[LOAD_SUPER_ATTR] == INLINE_CACHE_ENTRIES_LOAD_SUPER_ATTR);
    if (global_super != (PyObject *)&PySuper_Type) {
        SPECIALIZATION_FAIL(LOAD_SUPER_ATTR, SPEC_FAIL_SUPER_SHADOWED);
        goto fail;
    }
    if (!PyType_Check(cls)) {
        SPECIALIZATION_FAIL(LOAD_SUPER_ATTR, SPEC_FAIL_SUPER_BAD_CLASS);
        goto fail;
    }
    uint8_t load_code = load_method ? LOAD_SUPER_ATTR_METHOD : LOAD_SUPER_ATTR_ATTR;
    specialize(instr, load_code);
    return;
fail:
    unspecialize(instr);
}

typedef enum {
    OVERRIDING, /* Is an overriding descriptor, and will remain so. */
    METHOD, /* Attribute has Py_TPFLAGS_METHOD_DESCRIPTOR set */
    PROPERTY, /* Is a property */
    OBJECT_SLOT, /* Is an object slot descriptor */
    OTHER_SLOT, /* Is a slot descriptor of another type */
    NON_OVERRIDING, /* Is another non-overriding descriptor, and is an instance of an immutable class*/
    BUILTIN_CLASSMETHOD, /* Builtin methods with METH_CLASS */
    PYTHON_CLASSMETHOD, /* Python classmethod(func) object */
    NON_DESCRIPTOR, /* Is not a descriptor, and is an instance of an immutable class */
    MUTABLE,   /* Instance of a mutable class; might, or might not, be a descriptor */
    ABSENT, /* Attribute is not present on the class */
    DUNDER_CLASS, /* __class__ attribute */
    GETSET_OVERRIDDEN, /* __getattribute__ or __setattr__ has been overridden */
    GETATTRIBUTE_IS_PYTHON_FUNCTION  /* Descriptor requires calling a Python __getattribute__ */
} DescriptorClassification;


static DescriptorClassification
classify_descriptor(PyObject *descriptor, bool has_getattr)
{
    if (descriptor == NULL) {
        return ABSENT;
    }
    PyTypeObject *desc_cls = Py_TYPE(descriptor);
    if (!(desc_cls->tp_flags & Py_TPFLAGS_IMMUTABLETYPE)) {
        return MUTABLE;
    }
    if (desc_cls->tp_descr_set) {
        if (desc_cls == &PyMemberDescr_Type) {
            PyMemberDescrObject *member = (PyMemberDescrObject *)descriptor;
            struct PyMemberDef *dmem = member->d_member;
            if (dmem->type == Py_T_OBJECT_EX || dmem->type == _Py_T_OBJECT) {
                return OBJECT_SLOT;
            }
            return OTHER_SLOT;
        }
        if (desc_cls == &PyProperty_Type) {
            /* We can't detect at runtime whether an attribute exists
               with property. So that means we may have to call
               __getattr__. */
            return has_getattr ? GETSET_OVERRIDDEN : PROPERTY;
        }
        return OVERRIDING;
    }
    if (desc_cls->tp_descr_get) {
        if (desc_cls->tp_flags & Py_TPFLAGS_METHOD_DESCRIPTOR) {
            return METHOD;
        }
        if (Py_IS_TYPE(descriptor, &PyClassMethodDescr_Type)) {
            return BUILTIN_CLASSMETHOD;
        }
        if (Py_IS_TYPE(descriptor, &PyClassMethod_Type)) {
            return PYTHON_CLASSMETHOD;
        }
        return NON_OVERRIDING;
    }
    return NON_DESCRIPTOR;
}

static bool
descriptor_is_class(PyObject *descriptor, PyObject *name)
{
    return ((PyUnicode_CompareWithASCIIString(name, "__class__") == 0) &&
            (descriptor == _PyType_Lookup(&PyBaseObject_Type, name)));
}

static DescriptorClassification
analyze_descriptor_load(PyTypeObject *type, PyObject *name, PyObject **descr, unsigned int *tp_version) {
    bool has_getattr = false;
    bool have_ga_version = false;
    unsigned int ga_version;
    getattrofunc getattro_slot = type->tp_getattro;
    if (getattro_slot == PyObject_GenericGetAttr) {
        /* Normal attribute lookup; */
        has_getattr = false;
    }
    else if (getattro_slot == _Py_slot_tp_getattr_hook ||
        getattro_slot == _Py_slot_tp_getattro) {
        /* One or both of __getattribute__ or __getattr__ may have been
         overridden See typeobject.c for why these functions are special. */
        PyObject *getattribute = _PyType_LookupRefAndVersion(type,
                &_Py_ID(__getattribute__), &ga_version);
        have_ga_version = true;
        PyInterpreterState *interp = _PyInterpreterState_GET();
        bool has_custom_getattribute = getattribute != NULL &&
            getattribute != interp->callable_cache.object__getattribute__;
        PyObject *getattr = _PyType_Lookup(type, &_Py_ID(__getattr__));
        has_getattr = getattr != NULL;
        if (has_custom_getattribute) {
            if (!has_getattr &&
                Py_IS_TYPE(getattribute, &PyFunction_Type)) {
                *descr = getattribute;
                *tp_version = ga_version;
                return GETATTRIBUTE_IS_PYTHON_FUNCTION;
            }
            /* Potentially both __getattr__ and __getattribute__ are set.
               Too complicated */
            Py_DECREF(getattribute);
            *descr = NULL;
            *tp_version = ga_version;
            return GETSET_OVERRIDDEN;
        }
        /* Potentially has __getattr__ but no custom __getattribute__.
           Fall through to usual descriptor analysis.
           Usual attribute lookup should only be allowed at runtime
           if we can guarantee that there is no way an exception can be
           raised. This means some specializations, e.g. specializing
           for property() isn't safe.
        */
        Py_XDECREF(getattribute);
    }
    else {
        *descr = NULL;
        *tp_version = FT_ATOMIC_LOAD_UINT_RELAXED(type->tp_version_tag);
        return GETSET_OVERRIDDEN;
    }
    unsigned int descr_version;
    PyObject *descriptor = _PyType_LookupRefAndVersion(type, name, &descr_version);
    *descr = descriptor;
    *tp_version = have_ga_version ? ga_version : descr_version;
    if (descriptor_is_class(descriptor, name)) {
        return DUNDER_CLASS;
    }
    return classify_descriptor(descriptor, has_getattr);
}

static DescriptorClassification
analyze_descriptor_store(PyTypeObject *type, PyObject *name, PyObject **descr, unsigned int *tp_version)
{
    if (type->tp_setattro != PyObject_GenericSetAttr) {
        *descr = NULL;
        return GETSET_OVERRIDDEN;
    }
    PyObject *descriptor = _PyType_LookupRefAndVersion(type, name, tp_version);
    *descr = descriptor;
    if (descriptor_is_class(descriptor, name)) {
        return DUNDER_CLASS;
    }
    return classify_descriptor(descriptor, false);
}

static int
specialize_dict_access_inline(
    PyObject *owner, _Py_CODEUNIT *instr, PyTypeObject *type,
    PyObject *name, unsigned int tp_version,
    int base_op, int values_op)
{
    _PyAttrCache *cache = (_PyAttrCache *)(instr + 1);
    PyDictKeysObject *keys = ((PyHeapTypeObject *)type)->ht_cached_keys;
    assert(PyUnicode_CheckExact(name));
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(owner);
    Py_ssize_t index = _PyDictKeys_StringLookupSplit(keys, name);
    assert (index != DKIX_ERROR);
    if (index == DKIX_EMPTY) {
        SPECIALIZATION_FAIL(base_op, SPEC_FAIL_ATTR_NOT_IN_KEYS);
        return 0;
    }
    assert(index >= 0);
    assert(_PyObject_InlineValues(owner)->valid);
    char *value_addr = (char *)&_PyObject_InlineValues(owner)->values[index];
    Py_ssize_t offset = value_addr - (char *)owner;
    if (offset != (uint16_t)offset) {
        SPECIALIZATION_FAIL(base_op, SPEC_FAIL_OUT_OF_RANGE);
        return 0;
    }
    cache->index = (uint16_t)offset;
    write_u32(cache->version, tp_version);
    specialize(instr, values_op);
    return 1;
}

static int
specialize_dict_access_hint(
    PyDictObject *dict, _Py_CODEUNIT *instr, PyTypeObject *type,
    PyObject *name, unsigned int tp_version,
    int base_op, int hint_op)
{
    _PyAttrCache *cache = (_PyAttrCache *)(instr + 1);

    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(dict);
#ifdef Py_GIL_DISABLED
    _PyDict_EnsureSharedOnRead(dict);
#endif

    // We found an instance with a __dict__.
    if (_PyDict_HasSplitTable(dict)) {
        SPECIALIZATION_FAIL(base_op, SPEC_FAIL_ATTR_SPLIT_DICT);
        return 0;
    }
    Py_ssize_t index = _PyDict_LookupIndex(dict, name);
    if (index != (uint16_t)index) {
        SPECIALIZATION_FAIL(base_op,
                            index == DKIX_EMPTY ?
                            SPEC_FAIL_ATTR_NOT_IN_DICT :
                            SPEC_FAIL_OUT_OF_RANGE);
        return 0;
    }
    cache->index = (uint16_t)index;
    write_u32(cache->version, tp_version);
    specialize(instr, hint_op);
    return 1;
}


static int
specialize_dict_access(
    PyObject *owner, _Py_CODEUNIT *instr, PyTypeObject *type,
    DescriptorClassification kind, PyObject *name, unsigned int tp_version,
    int base_op, int values_op, int hint_op)
{
    assert(kind == NON_OVERRIDING || kind == NON_DESCRIPTOR || kind == ABSENT ||
        kind == BUILTIN_CLASSMETHOD || kind == PYTHON_CLASSMETHOD ||
        kind == METHOD);
    // No descriptor, or non overriding.
    if ((type->tp_flags & Py_TPFLAGS_MANAGED_DICT) == 0) {
        SPECIALIZATION_FAIL(base_op, SPEC_FAIL_ATTR_NOT_MANAGED_DICT);
        return 0;
    }
    if (type->tp_flags & Py_TPFLAGS_INLINE_VALUES &&
        FT_ATOMIC_LOAD_UINT8(_PyObject_InlineValues(owner)->valid) &&
        !(base_op == STORE_ATTR && _PyObject_GetManagedDict(owner) != NULL))
    {
        int res;
        Py_BEGIN_CRITICAL_SECTION(owner);
        PyDictObject *dict = _PyObject_GetManagedDict(owner);
        if (dict == NULL) {
            // managed dict, not materialized, inline values valid
            res = specialize_dict_access_inline(owner, instr, type, name,
                                                tp_version, base_op, values_op);
        }
        else {
            // lost race and dict was created, fail specialization
            SPECIALIZATION_FAIL(STORE_ATTR, SPEC_FAIL_OTHER);
            res = 0;
        }
        Py_END_CRITICAL_SECTION();
        return res;
    }
    else {
        PyDictObject *dict = _PyObject_GetManagedDict(owner);
        if (dict == NULL || !PyDict_CheckExact(dict)) {
            SPECIALIZATION_FAIL(base_op, SPEC_FAIL_NO_DICT);
            return 0;
        }
        int res;
        Py_BEGIN_CRITICAL_SECTION(dict);
        // materialized managed dict
        res = specialize_dict_access_hint(dict, instr, type, name,
                                          tp_version, base_op, hint_op);
        Py_END_CRITICAL_SECTION();
        return res;
    }
}

static int
specialize_attr_loadclassattr(PyObject *owner, _Py_CODEUNIT *instr,
                              PyObject *name, PyObject *descr,
                              unsigned int tp_version,
                              DescriptorClassification kind, bool is_method,
                              uint32_t shared_keys_version);
static int specialize_class_load_attr(PyObject* owner, _Py_CODEUNIT* instr, PyObject* name);

/* Returns true if instances of obj's class are
 * likely to have `name` in their __dict__.
 * For objects with inline values, we check in the shared keys.
 * For other objects, we check their actual dictionary.
 */
static bool
instance_has_key(PyObject *obj, PyObject *name, uint32_t *shared_keys_version)
{
    PyTypeObject *cls = Py_TYPE(obj);
    if ((cls->tp_flags & Py_TPFLAGS_MANAGED_DICT) == 0) {
        return false;
    }
    if (cls->tp_flags & Py_TPFLAGS_INLINE_VALUES) {
        PyDictKeysObject *keys = ((PyHeapTypeObject *)cls)->ht_cached_keys;
        Py_ssize_t index =
            _PyDictKeys_StringLookupAndVersion(keys, name, shared_keys_version);
        if (index >= 0) {
            return true;
        }
        if (FT_ATOMIC_LOAD_UINT8(_PyObject_InlineValues(obj)->valid)) {
            return false;
        }
    }
    PyDictObject *dict = _PyObject_GetManagedDict(obj);
    if (dict == NULL || !PyDict_CheckExact(dict)) {
        return false;
    }
    bool result;
    Py_BEGIN_CRITICAL_SECTION(dict);
    if (dict->ma_values) {
        result = false;
    }
    else {
        result = (_PyDict_LookupIndex(dict, name) >= 0);
    }
    Py_END_CRITICAL_SECTION();
    return result;
}

static int
do_specialize_instance_load_attr(PyObject* owner, _Py_CODEUNIT* instr, PyObject* name,
                                 bool shadow, uint32_t shared_keys_version,
                                 DescriptorClassification kind, PyObject *descr, unsigned int tp_version)
{
    _PyAttrCache *cache = (_PyAttrCache *)(instr + 1);
    PyTypeObject *type = Py_TYPE(owner);
    if (tp_version == 0) {
        SPECIALIZATION_FAIL(LOAD_ATTR, SPEC_FAIL_OUT_OF_VERSIONS);
        return -1;
    }
    uint8_t oparg = FT_ATOMIC_LOAD_UINT8_RELAXED(instr->op.arg);
    switch(kind) {
        case OVERRIDING:
            SPECIALIZATION_FAIL(LOAD_ATTR, SPEC_FAIL_ATTR_OVERRIDING_DESCRIPTOR);
            return -1;
        case METHOD:
        {
            if (shadow) {
                goto try_instance;
            }
            if (oparg & 1) {
                if (specialize_attr_loadclassattr(owner, instr, name, descr,
                                                  tp_version, kind, true,
                                                  shared_keys_version)) {
                    return 0;
                }
                else {
                    return -1;
                }
            }
            SPECIALIZATION_FAIL(LOAD_ATTR, SPEC_FAIL_ATTR_METHOD);
            return -1;
        }
        case PROPERTY:
        {
            _PyLoadMethodCache *lm_cache = (_PyLoadMethodCache *)(instr + 1);
            assert(Py_TYPE(descr) == &PyProperty_Type);
            PyObject *fget = ((_PyPropertyObject *)descr)->prop_get;
            if (fget == NULL) {
                SPECIALIZATION_FAIL(LOAD_ATTR, SPEC_FAIL_EXPECTED_ERROR);
                return -1;
            }
            if (!Py_IS_TYPE(fget, &PyFunction_Type)) {
                SPECIALIZATION_FAIL(LOAD_ATTR, SPEC_FAIL_ATTR_PROPERTY_NOT_PY_FUNCTION);
                return -1;
            }
            if (!function_check_args(fget, 1, LOAD_ATTR)) {
                return -1;
            }
            if (oparg & 1) {
                SPECIALIZATION_FAIL(LOAD_ATTR, SPEC_FAIL_ATTR_METHOD);
                return -1;
            }
            /* Don't specialize if PEP 523 is active */
            if (!_PyInterpreterState_IsSpecializationEnabled(_PyInterpreterState_GET())) {
                SPECIALIZATION_FAIL(LOAD_ATTR, SPEC_FAIL_OTHER);
                return -1;
            }
            #ifdef Py_GIL_DISABLED
            if (!_PyObject_HasDeferredRefcount(fget)) {
                SPECIALIZATION_FAIL(LOAD_ATTR, SPEC_FAIL_ATTR_DESCR_NOT_DEFERRED);
                return -1;
            }
            #endif
            uint32_t func_version = function_get_version(fget, LOAD_ATTR);
            if (func_version == 0) {
                return -1;
            }
            assert(tp_version != 0);
            write_u32(lm_cache->type_version, tp_version);
            write_u32(lm_cache->keys_version, func_version);
            /* borrowed */
            write_ptr(lm_cache->descr, fget);
            specialize(instr, LOAD_ATTR_PROPERTY);
            return 0;
        }
        case OBJECT_SLOT:
        {
            PyMemberDescrObject *member = (PyMemberDescrObject *)descr;
            struct PyMemberDef *dmem = member->d_member;
            Py_ssize_t offset = dmem->offset;
            if (!PyObject_TypeCheck(owner, member->d_common.d_type)) {
                SPECIALIZATION_FAIL(LOAD_ATTR, SPEC_FAIL_EXPECTED_ERROR);
                return -1;
            }
            if (dmem->flags & _Py_AFTER_ITEMS) {
                SPECIALIZATION_FAIL(LOAD_ATTR, SPEC_FAIL_ATTR_SLOT_AFTER_ITEMS);
                return -1;
            }
            if (dmem->flags & Py_AUDIT_READ) {
                SPECIALIZATION_FAIL(LOAD_ATTR, SPEC_FAIL_ATTR_AUDITED_SLOT);
                return -1;
            }
            if (offset < 0 || offset >= 0x2000) {
                SPECIALIZATION_FAIL(LOAD_ATTR, SPEC_FAIL_OUT_OF_RANGE);
                return -1;
            }
            assert(dmem->type == Py_T_OBJECT_EX || dmem->type == _Py_T_OBJECT);
            assert(offset > 0);
            uint16_t strict_tag = 0;
            if (!(dmem->flags & _Py_STRICT_SLOT_OPTIONAL)) {
                if (dmem->flags & _Py_STRICT_SLOT_INT) {
                    strict_tag = 1;
                }
                else if (dmem->flags & _Py_STRICT_SLOT_FLOAT) {
                    strict_tag = 2;
                }
                else if (dmem->flags & _Py_STRICT_SLOT_STR) {
                    strict_tag = 3;
                }
                else if (dmem->flags & _Py_STRICT_SLOT_BOOL) {
                    strict_tag = 4;
                }
            }
            cache->index = (uint16_t)offset | (uint16_t)(strict_tag << 13);
            write_u32(cache->version, tp_version);
            specialize(instr, LOAD_ATTR_SLOT);
            return 0;
        }
        case DUNDER_CLASS:
        {
            Py_ssize_t offset = offsetof(PyObject, ob_type);
            assert(offset == (uint16_t)offset);
            cache->index = (uint16_t)offset;
            write_u32(cache->version, tp_version);
            specialize(instr, LOAD_ATTR_SLOT);
            return 0;
        }
        case OTHER_SLOT:
            SPECIALIZATION_FAIL(LOAD_ATTR, SPEC_FAIL_ATTR_NON_OBJECT_SLOT);
            return -1;
        case MUTABLE:
            SPECIALIZATION_FAIL(LOAD_ATTR, SPEC_FAIL_ATTR_MUTABLE_CLASS);
            return -1;
        case GETSET_OVERRIDDEN:
            SPECIALIZATION_FAIL(LOAD_ATTR, SPEC_FAIL_OVERRIDDEN);
            return -1;
        case GETATTRIBUTE_IS_PYTHON_FUNCTION:
        {
            assert(Py_IS_TYPE(descr, &PyFunction_Type));
            _PyLoadMethodCache *lm_cache = (_PyLoadMethodCache *)(instr + 1);
            if (!function_check_args(descr, 2, LOAD_ATTR)) {
                return -1;
            }
            if (oparg & 1) {
                SPECIALIZATION_FAIL(LOAD_ATTR, SPEC_FAIL_ATTR_METHOD);
                return -1;
            }
            uint32_t version = function_get_version(descr, LOAD_ATTR);
            if (version == 0) {
                return -1;
            }
            /* Don't specialize if PEP 523 is active */
            if (!_PyInterpreterState_IsSpecializationEnabled(_PyInterpreterState_GET())) {
                SPECIALIZATION_FAIL(LOAD_ATTR, SPEC_FAIL_OTHER);
                return -1;
            }
            #ifdef Py_GIL_DISABLED
            if (!_PyObject_HasDeferredRefcount(descr)) {
                SPECIALIZATION_FAIL(LOAD_ATTR, SPEC_FAIL_ATTR_DESCR_NOT_DEFERRED);
                return -1;
            }
            #endif
            write_u32(lm_cache->keys_version, version);
            /* borrowed */
            write_ptr(lm_cache->descr, descr);
            write_u32(lm_cache->type_version, tp_version);
            specialize(instr, LOAD_ATTR_GETATTRIBUTE_OVERRIDDEN);
            return 0;
        }
        case BUILTIN_CLASSMETHOD:
        case PYTHON_CLASSMETHOD:
        case NON_OVERRIDING:
            if (shadow) {
                goto try_instance;
            }
            return -1;
        case NON_DESCRIPTOR:
            if (shadow) {
                goto try_instance;
            }
            if ((oparg & 1) == 0) {
                if (specialize_attr_loadclassattr(owner, instr, name, descr,
                                                  tp_version, kind, false,
                                                  shared_keys_version)) {
                    return 0;
                }
            }
            return -1;
        case ABSENT:
            if (shadow) {
                goto try_instance;
            }
            set_counter((_Py_BackoffCounter*)instr + 1, adaptive_counter_cooldown());
            return 0;
    }
    Py_UNREACHABLE();
try_instance:
    if (specialize_dict_access(owner, instr, type, kind, name, tp_version,
                               LOAD_ATTR, LOAD_ATTR_INSTANCE_VALUE, LOAD_ATTR_WITH_HINT))
    {
        return 0;
    }
    return -1;
}

static int
specialize_instance_load_attr(PyObject* owner, _Py_CODEUNIT* instr, PyObject* name)
{
    // 0 is not a valid version
    PyObject *descr = NULL;
    unsigned int tp_version = 0;
    PyTypeObject *type = Py_TYPE(owner);
    // Read the type version before the keys version, we could have a concurrent
    // modification of the split keys in which case we update the keys version and
    // then the type version, this ensures we will still deopt if that happens.
    DescriptorClassification kind = analyze_descriptor_load(type, name, &descr, &tp_version);
    uint32_t shared_keys_version = 0;
    bool shadow = instance_has_key(owner, name, &shared_keys_version);
    int result = do_specialize_instance_load_attr(owner, instr, name, shadow, shared_keys_version, kind, descr, tp_version);
    Py_XDECREF(descr);
    return result;
}

Py_NO_INLINE void
_Py_Specialize_LoadAttr(_PyStackRef owner_st, _Py_CODEUNIT *instr, PyObject *name)
{
    PyObject *owner = PyStackRef_AsPyObjectBorrow(owner_st);

    assert(ENABLE_SPECIALIZATION);
    assert(_PyOpcode_Caches[LOAD_ATTR] == INLINE_CACHE_ENTRIES_LOAD_ATTR);
    PyTypeObject *type = Py_TYPE(owner);
    bool fail;
    if (!_PyType_IsReady(type)) {
        // We *might* not really need this check, but we inherited it from
        // PyObject_GenericGetAttr and friends... and this way we still do the
        // right thing if someone forgets to call PyType_Ready(type):
        SPECIALIZATION_FAIL(LOAD_ATTR, SPEC_FAIL_OTHER);
        fail = true;
    }
    else if (PyModule_CheckExact(owner)) {
        fail = specialize_module_load_attr(owner, instr, name);
    }
    else if (PyType_Check(owner)) {
        fail = specialize_class_load_attr(owner, instr, name);
    }
    else {
        fail = specialize_instance_load_attr(owner, instr, name);
    }

    if (fail) {
        unspecialize(instr);
    }
}

Py_NO_INLINE void
_Py_Specialize_StoreAttr(_PyStackRef owner_st, _Py_CODEUNIT *instr, PyObject *name)
{
    PyObject *owner = PyStackRef_AsPyObjectBorrow(owner_st);

    assert(ENABLE_SPECIALIZATION);
    assert(_PyOpcode_Caches[STORE_ATTR] == INLINE_CACHE_ENTRIES_STORE_ATTR);
    PyObject *descr = NULL;
    _PyAttrCache *cache = (_PyAttrCache *)(instr + 1);
    PyTypeObject *type = Py_TYPE(owner);
    if (!_PyType_IsReady(type)) {
        // We *might* not really need this check, but we inherited it from
        // PyObject_GenericSetAttr and friends... and this way we still do the
        // right thing if someone forgets to call PyType_Ready(type):
        SPECIALIZATION_FAIL(STORE_ATTR, SPEC_FAIL_OTHER);
        goto fail;
    }
    if (PyModule_CheckExact(owner)) {
        SPECIALIZATION_FAIL(STORE_ATTR, SPEC_FAIL_OVERRIDDEN);
        goto fail;
    }
    unsigned int tp_version = 0;
    DescriptorClassification kind = analyze_descriptor_store(type, name, &descr, &tp_version);
    if (tp_version == 0) {
        goto fail;
    }
    assert(descr != NULL || kind == ABSENT || kind == GETSET_OVERRIDDEN);
    switch(kind) {
        case OVERRIDING:
            SPECIALIZATION_FAIL(STORE_ATTR, SPEC_FAIL_ATTR_OVERRIDING_DESCRIPTOR);
            goto fail;
        case METHOD:
            SPECIALIZATION_FAIL(STORE_ATTR, SPEC_FAIL_ATTR_METHOD);
            goto fail;
        case PROPERTY:
            SPECIALIZATION_FAIL(STORE_ATTR, SPEC_FAIL_ATTR_PROPERTY);
            goto fail;
        case OBJECT_SLOT:
        {
            PyMemberDescrObject *member = (PyMemberDescrObject *)descr;
            struct PyMemberDef *dmem = member->d_member;
            Py_ssize_t offset = dmem->offset;
            if (!PyObject_TypeCheck(owner, member->d_common.d_type)) {
                SPECIALIZATION_FAIL(STORE_ATTR, SPEC_FAIL_EXPECTED_ERROR);
                goto fail;
            }
            if (dmem->flags & _Py_AFTER_ITEMS) {
                SPECIALIZATION_FAIL(LOAD_ATTR, SPEC_FAIL_ATTR_SLOT_AFTER_ITEMS);
                goto fail;
            }
            if (dmem->flags & Py_READONLY) {
                SPECIALIZATION_FAIL(STORE_ATTR, SPEC_FAIL_ATTR_READ_ONLY);
                goto fail;
            }
            if (offset != (uint16_t)offset || offset >= 0x2000) {
                SPECIALIZATION_FAIL(STORE_ATTR, SPEC_FAIL_OUT_OF_RANGE);
                goto fail;
            }
            assert(dmem->type == Py_T_OBJECT_EX || dmem->type == _Py_T_OBJECT);
            assert(offset > 0);
            if (dmem->flags & (_Py_STRICT_SLOT_LIST_INT | _Py_STRICT_SLOT_LIST_FLOAT |
                               _Py_STRICT_SLOT_DICT_INT | _Py_STRICT_SLOT_DICT_FLOAT |
                               _Py_STRICT_SLOT_OBJTYPE |
                               _Py_STRICT_SLOT_TUPLE_INT | _Py_STRICT_SLOT_SET_INT))
            {
                SPECIALIZATION_FAIL(STORE_ATTR, SPEC_FAIL_OTHER);
                goto fail;
            }
            if ((dmem->flags & _Py_STRICT_SLOT_OPTIONAL) &&
                (dmem->flags & _Py_STRICT_SLOT_BOOL))
            {
                SPECIALIZATION_FAIL(STORE_ATTR, SPEC_FAIL_OTHER);
                goto fail;
            }
            uint16_t strict_tag = 0;
            if (dmem->flags & _Py_STRICT_SLOT_INT) {
                strict_tag = ((dmem->flags & _Py_STRICT_SLOT_OPTIONAL) ? 5 : 1) << 13;
            }
            else if (dmem->flags & _Py_STRICT_SLOT_FLOAT) {
                strict_tag = ((dmem->flags & _Py_STRICT_SLOT_OPTIONAL) ? 6 : 2) << 13;
            }
            else if (dmem->flags & _Py_STRICT_SLOT_STR) {
                strict_tag = ((dmem->flags & _Py_STRICT_SLOT_OPTIONAL) ? 7 : 3) << 13;
            }
            else if (dmem->flags & _Py_STRICT_SLOT_BOOL) {
                strict_tag = 4 << 13;
            }
            cache->index = (uint16_t)offset | strict_tag;
            write_u32(cache->version, tp_version);
            specialize(instr, STORE_ATTR_SLOT);
            goto success;
        }
        case DUNDER_CLASS:
        case OTHER_SLOT:
            SPECIALIZATION_FAIL(STORE_ATTR, SPEC_FAIL_ATTR_NON_OBJECT_SLOT);
            goto fail;
        case MUTABLE:
            SPECIALIZATION_FAIL(STORE_ATTR, SPEC_FAIL_ATTR_MUTABLE_CLASS);
            goto fail;
        case GETATTRIBUTE_IS_PYTHON_FUNCTION:
        case GETSET_OVERRIDDEN:
            SPECIALIZATION_FAIL(STORE_ATTR, SPEC_FAIL_OVERRIDDEN);
            goto fail;
        case BUILTIN_CLASSMETHOD:
            SPECIALIZATION_FAIL(STORE_ATTR, SPEC_FAIL_ATTR_BUILTIN_CLASS_METHOD_OBJ);
            goto fail;
        case PYTHON_CLASSMETHOD:
            SPECIALIZATION_FAIL(STORE_ATTR, SPEC_FAIL_ATTR_CLASS_METHOD_OBJ);
            goto fail;
        case NON_OVERRIDING:
            SPECIALIZATION_FAIL(STORE_ATTR, SPEC_FAIL_ATTR_CLASS_ATTR_DESCRIPTOR);
            goto fail;
        case NON_DESCRIPTOR:
            if (!_Py_datamodel_opt_enabled) {
                SPECIALIZATION_FAIL(STORE_ATTR, SPEC_FAIL_ATTR_CLASS_ATTR_SIMPLE);
                goto fail;
            }
            _Py_FALLTHROUGH;
        case ABSENT:
            if (specialize_dict_access(owner, instr, type, kind, name, tp_version,
                                       STORE_ATTR, STORE_ATTR_INSTANCE_VALUE,
                                       STORE_ATTR_WITH_HINT)) {
                goto success;
            }
    }
fail:
    Py_XDECREF(descr);
    unspecialize(instr);
    return;
success:
    Py_XDECREF(descr);
    return;
}

#ifdef Py_STATS
static int
load_attr_fail_kind(DescriptorClassification kind)
{
    switch (kind) {
        case OVERRIDING:
            return SPEC_FAIL_ATTR_OVERRIDING_DESCRIPTOR;
        case METHOD:
            return SPEC_FAIL_ATTR_METHOD;
        case PROPERTY:
            return SPEC_FAIL_ATTR_PROPERTY;
        case OBJECT_SLOT:
            return SPEC_FAIL_ATTR_OBJECT_SLOT;
        case OTHER_SLOT:
            return SPEC_FAIL_ATTR_NON_OBJECT_SLOT;
        case DUNDER_CLASS:
            return SPEC_FAIL_OTHER;
        case MUTABLE:
            return SPEC_FAIL_ATTR_MUTABLE_CLASS;
        case GETSET_OVERRIDDEN:
        case GETATTRIBUTE_IS_PYTHON_FUNCTION:
            return SPEC_FAIL_OVERRIDDEN;
        case BUILTIN_CLASSMETHOD:
            return SPEC_FAIL_ATTR_BUILTIN_CLASS_METHOD;
        case PYTHON_CLASSMETHOD:
            return SPEC_FAIL_ATTR_CLASS_METHOD_OBJ;
        case NON_OVERRIDING:
            return SPEC_FAIL_ATTR_NON_OVERRIDING_DESCRIPTOR;
        case NON_DESCRIPTOR:
            return SPEC_FAIL_ATTR_NOT_DESCRIPTOR;
        case ABSENT:
            return SPEC_FAIL_ATTR_INSTANCE_ATTRIBUTE;
    }
    Py_UNREACHABLE();
}
#endif   // Py_STATS

static int
specialize_class_load_attr(PyObject *owner, _Py_CODEUNIT *instr,
                             PyObject *name)
{
    assert(PyType_Check(owner));
    PyTypeObject *cls = (PyTypeObject *)owner;
    _PyLoadMethodCache *cache = (_PyLoadMethodCache *)(instr + 1);
    if (Py_TYPE(cls)->tp_getattro != _Py_type_getattro) {
        SPECIALIZATION_FAIL(LOAD_ATTR, SPEC_FAIL_ATTR_METACLASS_OVERRIDDEN);
        return -1;
    }
    unsigned int meta_version = 0;
    PyObject *metadescriptor = _PyType_LookupRefAndVersion(Py_TYPE(cls), name, &meta_version);
    DescriptorClassification metakind = classify_descriptor(metadescriptor, false);
    Py_XDECREF(metadescriptor);
    switch (metakind) {
        case METHOD:
        case NON_DESCRIPTOR:
        case NON_OVERRIDING:
        case BUILTIN_CLASSMETHOD:
        case PYTHON_CLASSMETHOD:
        case ABSENT:
            break;
        default:
            SPECIALIZATION_FAIL(LOAD_ATTR, SPEC_FAIL_ATTR_METACLASS_ATTRIBUTE);
            return -1;
    }
    PyObject *descr = NULL;
    DescriptorClassification kind = 0;
    unsigned int tp_version = 0;
    kind = analyze_descriptor_load(cls, name, &descr, &tp_version);
    if (tp_version == 0) {
        SPECIALIZATION_FAIL(LOAD_ATTR, SPEC_FAIL_OUT_OF_VERSIONS);
        Py_XDECREF(descr);
        return -1;
    }
    bool metaclass_check = false;
    if ((Py_TYPE(cls)->tp_flags & Py_TPFLAGS_IMMUTABLETYPE) == 0) {
        metaclass_check = true;
        if (meta_version == 0) {
            SPECIALIZATION_FAIL(LOAD_ATTR, SPEC_FAIL_OUT_OF_VERSIONS);
            Py_XDECREF(descr);
            return -1;
        }
    }
    switch (kind) {
        case MUTABLE:
            // special case for enums which has Py_TYPE(descr) == cls
            // so guarding on type version is sufficient
            if (Py_TYPE(descr) != cls) {
                SPECIALIZATION_FAIL(LOAD_ATTR, SPEC_FAIL_ATTR_MUTABLE_CLASS);
                Py_XDECREF(descr);
                return -1;
            }
            if (Py_TYPE(descr)->tp_descr_get || Py_TYPE(descr)->tp_descr_set) {
                SPECIALIZATION_FAIL(LOAD_ATTR, SPEC_FAIL_ATTR_OVERRIDING_DESCRIPTOR);
                Py_XDECREF(descr);
                return -1;
            }
            _Py_FALLTHROUGH;
        case METHOD:
        case NON_DESCRIPTOR:
#ifdef Py_GIL_DISABLED
            maybe_enable_deferred_ref_count(descr);
#endif
            write_ptr(cache->descr, descr);
            if (metaclass_check) {
                write_u32(cache->keys_version, tp_version);
                write_u32(cache->type_version, meta_version);
                specialize(instr, LOAD_ATTR_CLASS_WITH_METACLASS_CHECK);
            }
            else {
                write_u32(cache->type_version, tp_version);
                specialize(instr, LOAD_ATTR_CLASS);
            }
            Py_XDECREF(descr);
            return 0;
#ifdef Py_STATS
        case ABSENT:
            SPECIALIZATION_FAIL(LOAD_ATTR, SPEC_FAIL_EXPECTED_ERROR);
            Py_XDECREF(descr);
            return -1;
#endif
        default:
            SPECIALIZATION_FAIL(LOAD_ATTR, load_attr_fail_kind(kind));
            Py_XDECREF(descr);
            return -1;
    }
}

// Please collect stats carefully before and after modifying. A subtle change
// can cause a significant drop in cache hits. A possible test is
// python.exe -m test_typing test_re test_dis test_zlib.
static int
specialize_attr_loadclassattr(PyObject *owner, _Py_CODEUNIT *instr,
                              PyObject *name, PyObject *descr,
                              unsigned int tp_version,
                              DescriptorClassification kind, bool is_method,
                              uint32_t shared_keys_version)
{
    _PyLoadMethodCache *cache = (_PyLoadMethodCache *)(instr + 1);
    PyTypeObject *owner_cls = Py_TYPE(owner);

    assert(descr != NULL);
    assert((is_method && kind == METHOD) || (!is_method && kind == NON_DESCRIPTOR));

    #ifdef Py_GIL_DISABLED
    if (!_PyObject_HasDeferredRefcount(descr)) {
        SPECIALIZATION_FAIL(LOAD_ATTR, SPEC_FAIL_ATTR_DESCR_NOT_DEFERRED);
        return 0;
    }
    #endif

    unsigned long tp_flags = PyType_GetFlags(owner_cls);
    if (tp_flags & Py_TPFLAGS_INLINE_VALUES) {
        #ifndef Py_GIL_DISABLED
        assert(_PyDictKeys_StringLookup(
                   ((PyHeapTypeObject *)owner_cls)->ht_cached_keys, name) < 0);
        #endif
        if (shared_keys_version == 0) {
            SPECIALIZATION_FAIL(LOAD_ATTR, SPEC_FAIL_OUT_OF_VERSIONS);
            return 0;
        }
        specialize(instr, is_method ? LOAD_ATTR_METHOD_WITH_VALUES : LOAD_ATTR_NONDESCRIPTOR_WITH_VALUES);
    }
    else {
        Py_ssize_t dictoffset;
        if (tp_flags & Py_TPFLAGS_MANAGED_DICT) {
            dictoffset = MANAGED_DICT_OFFSET;
        }
        else {
            dictoffset = owner_cls->tp_dictoffset;
            if (dictoffset < 0 || dictoffset > INT16_MAX + MANAGED_DICT_OFFSET) {
                SPECIALIZATION_FAIL(LOAD_ATTR, SPEC_FAIL_OUT_OF_RANGE);
                return 0;
            }
        }
        if (dictoffset == 0) {
            specialize(instr, is_method ? LOAD_ATTR_METHOD_NO_DICT : LOAD_ATTR_NONDESCRIPTOR_NO_DICT);
        }
        else if (is_method) {
            PyObject **addr = (PyObject **)((char *)owner + dictoffset);
            PyObject *dict = FT_ATOMIC_LOAD_PTR_ACQUIRE(*addr);
            if (dict) {
                SPECIALIZATION_FAIL(LOAD_ATTR, SPEC_FAIL_ATTR_NOT_MANAGED_DICT);
                return 0;
            }
            /* Cache entries must be unsigned values, so we offset the
             * dictoffset by MANAGED_DICT_OFFSET.
             * We do the reverse offset in LOAD_ATTR_METHOD_LAZY_DICT */
            dictoffset -= MANAGED_DICT_OFFSET;
            assert(((uint16_t)dictoffset) == dictoffset);
            cache->dict_offset = (uint16_t)dictoffset;
            specialize(instr, LOAD_ATTR_METHOD_LAZY_DICT);
        }
        else {
            SPECIALIZATION_FAIL(LOAD_ATTR, SPEC_FAIL_ATTR_CLASS_ATTR_SIMPLE);
            return 0;
        }
    }
    /* `descr` is borrowed. This is safe for methods (even inherited ones from
    *  super classes!) as long as tp_version_tag is validated for two main reasons:
    *
    *  1. The class will always hold a reference to the method so it will
    *  usually not be GC-ed. Should it be deleted in Python, e.g.
    *  `del obj.meth`, tp_version_tag will be invalidated, because of reason 2.
    *
    *  2. The pre-existing type method cache (MCACHE) uses the same principles
    *  of caching a borrowed descriptor. The MCACHE infrastructure does all the
    *  heavy lifting for us. E.g. it invalidates tp_version_tag on any MRO
    *  modification, on any type object change along said MRO, etc. (see
    *  PyType_Modified usages in typeobject.c). The MCACHE has been
    *  working since Python 2.6 and it's battle-tested.
    */
    write_u32(cache->type_version, tp_version);
    write_ptr(cache->descr, descr);
    return 1;
}

static void
specialize_load_global_lock_held(
    PyObject *globals, PyObject *builtins,
    _Py_CODEUNIT *instr, PyObject *name)
{
    assert(ENABLE_SPECIALIZATION);
    assert(_PyOpcode_Caches[LOAD_GLOBAL] == INLINE_CACHE_ENTRIES_LOAD_GLOBAL);
    /* Use inline cache */
    _PyLoadGlobalCache *cache = (_PyLoadGlobalCache *)(instr + 1);
    assert(PyUnicode_CheckExact(name));
    if (!PyDict_CheckExact(globals)) {
        SPECIALIZATION_FAIL(LOAD_GLOBAL, SPEC_FAIL_LOAD_GLOBAL_NON_DICT);
        goto fail;
    }
    PyDictKeysObject * globals_keys = ((PyDictObject *)globals)->ma_keys;
    if (globals_keys->dk_kind != DICT_KEYS_UNICODE) {
        SPECIALIZATION_FAIL(LOAD_GLOBAL, SPEC_FAIL_LOAD_GLOBAL_NON_STRING_OR_SPLIT);
        goto fail;
    }
    PyObject *value;
    Py_ssize_t index = _PyDict_LookupIndexAndValue((PyDictObject *)globals, name, &value);
    if (index == DKIX_ERROR) {
        SPECIALIZATION_FAIL(LOAD_GLOBAL, SPEC_FAIL_EXPECTED_ERROR);
        goto fail;
    }
    if (value != NULL && PyLazyImport_CheckExact(value)) {
        SPECIALIZATION_FAIL(LOAD_GLOBAL, SPEC_FAIL_ATTR_MODULE_LAZY_VALUE);
        goto fail;
    }
    PyInterpreterState *interp = _PyInterpreterState_GET();
    if (index != DKIX_EMPTY) {
        if (index != (uint16_t)index) {
            SPECIALIZATION_FAIL(LOAD_GLOBAL, SPEC_FAIL_OUT_OF_RANGE);
            goto fail;
        }
        uint32_t keys_version = _PyDict_GetKeysVersionForCurrentState(
                interp, (PyDictObject*) globals);
        if (keys_version == 0) {
            SPECIALIZATION_FAIL(LOAD_GLOBAL, SPEC_FAIL_OUT_OF_VERSIONS);
            goto fail;
        }
        if (keys_version != (uint16_t)keys_version) {
            SPECIALIZATION_FAIL(LOAD_GLOBAL, SPEC_FAIL_OUT_OF_RANGE);
            goto fail;
        }
        PyDict_Watch(MODULE_WATCHER_ID, globals);
#ifdef Py_GIL_DISABLED
        maybe_enable_deferred_ref_count(value);
#endif
        cache->index = (uint16_t)index;
        cache->module_keys_version = (uint16_t)keys_version;
        specialize(instr, LOAD_GLOBAL_MODULE);
        return;
    }
    if (!PyDict_CheckExact(builtins)) {
        SPECIALIZATION_FAIL(LOAD_GLOBAL, SPEC_FAIL_LOAD_GLOBAL_NON_DICT);
        goto fail;
    }
    PyDictKeysObject * builtin_keys = ((PyDictObject *)builtins)->ma_keys;
    if (builtin_keys->dk_kind != DICT_KEYS_UNICODE) {
        SPECIALIZATION_FAIL(LOAD_GLOBAL, SPEC_FAIL_LOAD_GLOBAL_NON_STRING_OR_SPLIT);
        goto fail;
    }
    index = _PyDict_LookupIndexAndValue((PyDictObject *)builtins, name, &value);
    if (index == DKIX_ERROR) {
        SPECIALIZATION_FAIL(LOAD_GLOBAL, SPEC_FAIL_EXPECTED_ERROR);
        goto fail;
    }
    if (value != NULL && PyLazyImport_CheckExact(value)) {
        SPECIALIZATION_FAIL(LOAD_GLOBAL, SPEC_FAIL_ATTR_MODULE_LAZY_VALUE);
        goto fail;
    }
    if (index != (uint16_t)index) {
        SPECIALIZATION_FAIL(LOAD_GLOBAL, SPEC_FAIL_OUT_OF_RANGE);
        goto fail;
    }
    uint32_t globals_version = _PyDict_GetKeysVersionForCurrentState(
            interp, (PyDictObject*) globals);
    if (globals_version == 0) {
        SPECIALIZATION_FAIL(LOAD_GLOBAL, SPEC_FAIL_OUT_OF_VERSIONS);
        goto fail;
    }
    if (globals_version != (uint16_t)globals_version) {
        SPECIALIZATION_FAIL(LOAD_GLOBAL, SPEC_FAIL_OUT_OF_RANGE);
        goto fail;
    }
    PyDict_Watch(MODULE_WATCHER_ID, globals);
    uint32_t builtins_version = _PyDict_GetKeysVersionForCurrentState(
            interp, (PyDictObject*) builtins);
    if (builtins_version == 0) {
        SPECIALIZATION_FAIL(LOAD_GLOBAL, SPEC_FAIL_OUT_OF_VERSIONS);
        goto fail;
    }
    if (builtins_version > UINT16_MAX) {
        SPECIALIZATION_FAIL(LOAD_GLOBAL, SPEC_FAIL_OUT_OF_RANGE);
        goto fail;
    }
    PyDict_Watch(MODULE_WATCHER_ID, builtins);
    cache->index = (uint16_t)index;
    cache->module_keys_version = (uint16_t)globals_version;
    cache->builtin_keys_version = (uint16_t)builtins_version;
    specialize(instr, LOAD_GLOBAL_BUILTIN);
    return;
fail:
    unspecialize(instr);
}

Py_NO_INLINE void
_Py_Specialize_LoadGlobal(
    PyObject *globals, PyObject *builtins,
    _Py_CODEUNIT *instr, PyObject *name)
{
#ifdef Py_GIL_DISABLED
    if (PyMutex_IsLocked(&globals->ob_mutex) || PyMutex_IsLocked(&builtins->ob_mutex)) {
        // Skip specialization if either dictionary is locked to avoid lock
        // contention.
        unspecialize(instr);
        return;
    }
#endif
    Py_BEGIN_CRITICAL_SECTION2(globals, builtins);
    specialize_load_global_lock_held(globals, builtins, instr, name);
    Py_END_CRITICAL_SECTION2();
}

static int
function_kind(PyCodeObject *code) {
    int flags = code->co_flags;
    if ((flags & (CO_VARKEYWORDS | CO_VARARGS)) || code->co_kwonlyargcount) {
        return SPEC_FAIL_CODE_COMPLEX_PARAMETERS;
    }
    if ((flags & CO_OPTIMIZED) == 0) {
        return SPEC_FAIL_CODE_NOT_OPTIMIZED;
    }
    return SIMPLE_FUNCTION;
}

/* Returning false indicates a failure. */
static bool
function_check_args(PyObject *o, int expected_argcount, int opcode)
{
    assert(Py_IS_TYPE(o, &PyFunction_Type));
    PyFunctionObject *func = (PyFunctionObject *)o;
    PyCodeObject *fcode = (PyCodeObject *)func->func_code;
    int kind = function_kind(fcode);
    if (kind != SIMPLE_FUNCTION) {
        SPECIALIZATION_FAIL(opcode, kind);
        return false;
    }
    if (fcode->co_argcount != expected_argcount) {
        SPECIALIZATION_FAIL(opcode, SPEC_FAIL_WRONG_NUMBER_ARGUMENTS);
        return false;
    }
    return true;
}

/* Returning 0 indicates a failure. */
static uint32_t
function_get_version(PyObject *o, int opcode)
{
    assert(Py_IS_TYPE(o, &PyFunction_Type));
    PyFunctionObject *func = (PyFunctionObject *)o;
    uint32_t version = _PyFunction_GetVersionForCurrentState(func);
    if (!_PyFunction_IsVersionValid(version)) {
        SPECIALIZATION_FAIL(opcode, SPEC_FAIL_OUT_OF_VERSIONS);
        return 0;
    }
    return version;
}

#ifdef Py_STATS
static int
store_subscr_fail_kind(PyObject *container, PyObject *sub)
{
    PyTypeObject *container_type = Py_TYPE(container);
    PyMappingMethods *as_mapping = container_type->tp_as_mapping;
    if (as_mapping && (as_mapping->mp_ass_subscript
                       == PyDict_Type.tp_as_mapping->mp_ass_subscript)) {
        return SPEC_FAIL_SUBSCR_DICT_SUBCLASS_NO_OVERRIDE;
    }
    if (PyObject_CheckBuffer(container)) {
        if (PyLong_CheckExact(sub) && (!_PyLong_IsNonNegativeCompact((PyLongObject *)sub))) {
            return SPEC_FAIL_OUT_OF_RANGE;
        }
        else if (strcmp(container_type->tp_name, "array.array") == 0) {
            if (PyLong_CheckExact(sub)) {
                return SPEC_FAIL_SUBSCR_ARRAY_INT;
            }
            else if (PySlice_Check(sub)) {
                return SPEC_FAIL_SUBSCR_ARRAY_SLICE;
            }
            else {
                return SPEC_FAIL_OTHER;
            }
        }
        else if (PyByteArray_CheckExact(container)) {
            if (PyLong_CheckExact(sub)) {
                return SPEC_FAIL_SUBSCR_BYTEARRAY_INT;
            }
            else if (PySlice_Check(sub)) {
                return SPEC_FAIL_SUBSCR_BYTEARRAY_SLICE;
            }
            else {
                return SPEC_FAIL_OTHER;
            }
        }
        else {
            if (PyLong_CheckExact(sub)) {
                return SPEC_FAIL_SUBSCR_BUFFER_INT;
            }
            else if (PySlice_Check(sub)) {
                return SPEC_FAIL_SUBSCR_BUFFER_SLICE;
            }
            else {
                return SPEC_FAIL_OTHER;
            }
        }
        return SPEC_FAIL_OTHER;
    }
    PyObject *descriptor = _PyType_Lookup(container_type, &_Py_ID(__setitem__));
    if (descriptor && Py_TYPE(descriptor) == &PyFunction_Type) {
        PyFunctionObject *func = (PyFunctionObject *)descriptor;
        PyCodeObject *code = (PyCodeObject *)func->func_code;
        int kind = function_kind(code);
        if (kind == SIMPLE_FUNCTION) {
            return SPEC_FAIL_SUBSCR_PY_SIMPLE;
        }
        else {
            return SPEC_FAIL_SUBSCR_PY_OTHER;
        }
    }
    return SPEC_FAIL_OTHER;
}
#endif

Py_NO_INLINE void
_Py_Specialize_StoreSubscr(_PyStackRef container_st, _PyStackRef sub_st, _Py_CODEUNIT *instr)
{
    PyObject *container = PyStackRef_AsPyObjectBorrow(container_st);
    PyObject *sub = PyStackRef_AsPyObjectBorrow(sub_st);

    assert(ENABLE_SPECIALIZATION);
    PyTypeObject *container_type = Py_TYPE(container);
    if (container_type == &PyList_Type) {
        if (PyLong_CheckExact(sub)) {
            if (_PyLong_IsNonNegativeCompact((PyLongObject *)sub)
                && ((PyLongObject *)sub)->long_value.ob_digit[0] < (size_t)PyList_GET_SIZE(container))
            {
                specialize(instr, STORE_SUBSCR_LIST_INT);
                return;
            }
            else {
                SPECIALIZATION_FAIL(STORE_SUBSCR, SPEC_FAIL_OUT_OF_RANGE);
                unspecialize(instr);
                return;
            }
        }
        else if (PySlice_Check(sub)) {
            SPECIALIZATION_FAIL(STORE_SUBSCR, SPEC_FAIL_SUBSCR_LIST_SLICE);
            unspecialize(instr);
            return;
        }
        else {
            SPECIALIZATION_FAIL(STORE_SUBSCR, SPEC_FAIL_OTHER);
            unspecialize(instr);
            return;
        }
    }
    if (container_type->tp_as_mapping != NULL &&
        container_type->tp_as_mapping->mp_ass_subscript == _PyDict_StoreSubscript)
    {
        specialize(instr, STORE_SUBSCR_DICT);
        return;
    }
    SPECIALIZATION_FAIL(STORE_SUBSCR, store_subscr_fail_kind(container, sub));
    unspecialize(instr);
}

/* Returns a strong reference. */
static PyObject *
get_init_for_simple_managed_python_class(PyTypeObject *tp, unsigned int *tp_version)
{
    assert(tp->tp_new == PyBaseObject_Type.tp_new);
    if (tp->tp_alloc != PyType_GenericAlloc) {
        SPECIALIZATION_FAIL(CALL, SPEC_FAIL_OVERRIDDEN);
        return NULL;
    }
    unsigned long tp_flags = PyType_GetFlags(tp);
    if (!(tp_flags & Py_TPFLAGS_HEAPTYPE)) {
        /* Is this possible? */
        SPECIALIZATION_FAIL(CALL, SPEC_FAIL_EXPECTED_ERROR);
        return NULL;
    }
    PyObject *init = _PyType_LookupRefAndVersion(tp, &_Py_ID(__init__), tp_version);
    if (init == NULL || !PyFunction_Check(init)) {
        SPECIALIZATION_FAIL(CALL, SPEC_FAIL_CALL_INIT_NOT_PYTHON);
        Py_XDECREF(init);
        return NULL;
    }
    int kind = function_kind((PyCodeObject *)PyFunction_GET_CODE(init));
    if (kind != SIMPLE_FUNCTION) {
        SPECIALIZATION_FAIL(CALL, SPEC_FAIL_CALL_INIT_NOT_SIMPLE);
        Py_DECREF(init);
        return NULL;
    }
    return init;
}

static int
specialize_class_call(PyObject *callable, _Py_CODEUNIT *instr, int nargs)
{
    assert(PyType_Check(callable));
    PyTypeObject *tp = _PyType_CAST(callable);
    if (tp->tp_flags & Py_TPFLAGS_IMMUTABLETYPE) {
        int oparg = instr->op.arg;
        if (nargs == 1 && oparg == 1) {
            if (tp == &PyUnicode_Type) {
                specialize(instr, CALL_STR_1);
                return 0;
            }
            else if (tp == &PyType_Type) {
                specialize(instr, CALL_TYPE_1);
                return 0;
            }
            else if (tp == &PyTuple_Type) {
                specialize(instr, CALL_TUPLE_1);
                return 0;
            }
        }
        if (tp->tp_vectorcall != NULL) {
            specialize(instr, CALL_BUILTIN_CLASS);
            return 0;
        }
        if (!(tp->tp_flags & Py_TPFLAGS_HEAPTYPE) || tp->tp_new != PyBaseObject_Type.tp_new) {
            goto generic;
        }
    }
    if (Py_TYPE(tp) != &PyType_Type) {
        goto generic;
    }
    if (tp->tp_new == PyBaseObject_Type.tp_new) {
        unsigned int tp_version = 0;
        PyObject *init = get_init_for_simple_managed_python_class(tp, &tp_version);
        if (!tp_version) {
            SPECIALIZATION_FAIL(CALL, SPEC_FAIL_OUT_OF_VERSIONS);
            Py_XDECREF(init);
            return -1;
        }
        if (init != NULL && _PyType_CacheInitForSpecialization(
                                (PyHeapTypeObject *)tp, init, tp_version)) {
            _PyCallCache *cache = (_PyCallCache *)(instr + 1);
            write_u32(cache->func_version, tp_version);
            specialize(instr, CALL_ALLOC_AND_ENTER_INIT);
            Py_DECREF(init);
            return 0;
        }
        Py_XDECREF(init);
    }
generic:
    specialize(instr, CALL_NON_PY_GENERAL);
    return 0;
}

static int
specialize_method_descriptor(PyMethodDescrObject *descr, PyObject *self_or_null,
                             _Py_CODEUNIT *instr, int nargs)
{
    switch (descr->d_method->ml_flags & _Py_METH_CALL_FLAGS) {
        case METH_NOARGS: {
            if (nargs != 1) {
                SPECIALIZATION_FAIL(CALL, SPEC_FAIL_WRONG_NUMBER_ARGUMENTS);
                return -1;
            }
            specialize(instr, CALL_METHOD_DESCRIPTOR_NOARGS);
            return 0;
        }
        case METH_O: {
            if (nargs != 2) {
                SPECIALIZATION_FAIL(CALL, SPEC_FAIL_WRONG_NUMBER_ARGUMENTS);
                return -1;
            }
            PyInterpreterState *interp = _PyInterpreterState_GET();
            PyObject *list_append = interp->callable_cache.list_append;
            int oparg = instr->op.arg;
            if ((PyObject *)descr == list_append && oparg == 1) {
                assert(self_or_null != NULL);
                if (PyList_CheckExact(self_or_null)) {
                    specialize(instr, CALL_LIST_APPEND);
                    return 0;
                }
            }
            specialize(instr, CALL_METHOD_DESCRIPTOR_O);
            return 0;
        }
        case METH_FASTCALL: {
            specialize(instr, CALL_METHOD_DESCRIPTOR_FAST);
            return 0;
        }
        case METH_FASTCALL | METH_KEYWORDS: {
            specialize(instr, CALL_METHOD_DESCRIPTOR_FAST_WITH_KEYWORDS);
            return 0;
        }
    }
    specialize(instr, CALL_NON_PY_GENERAL);
    return 0;
}

static int
specialize_py_call(PyFunctionObject *func, _Py_CODEUNIT *instr, int nargs,
                   bool bound_method)
{
    _PyCallCache *cache = (_PyCallCache *)(instr + 1);
    PyCodeObject *code = (PyCodeObject *)func->func_code;
    int kind = function_kind(code);
    /* Don't specialize if PEP 523 is active */
    if (!_PyInterpreterState_IsSpecializationEnabled(_PyInterpreterState_GET())) {
        SPECIALIZATION_FAIL(CALL, SPEC_FAIL_CALL_PEP_523);
        return -1;
    }
    if (func->vectorcall != _PyFunction_Vectorcall) {
        SPECIALIZATION_FAIL(CALL, SPEC_FAIL_CALL_VECTORCALL);
        return -1;
    }
    int argcount = -1;
    if (kind == SPEC_FAIL_CODE_NOT_OPTIMIZED) {
        SPECIALIZATION_FAIL(CALL, SPEC_FAIL_CODE_NOT_OPTIMIZED);
        return -1;
    }
    if (kind == SIMPLE_FUNCTION) {
        argcount = code->co_argcount;
    }
    int version = _PyFunction_GetVersionForCurrentState(func);
    if (!_PyFunction_IsVersionValid(version)) {
        SPECIALIZATION_FAIL(CALL, SPEC_FAIL_OUT_OF_VERSIONS);
        return -1;
    }
    write_u32(cache->func_version, version);
    uint8_t opcode;
    if (argcount == nargs + bound_method) {
        opcode =
            bound_method ? CALL_BOUND_METHOD_EXACT_ARGS : CALL_PY_EXACT_ARGS;
    }
    else {
        opcode = bound_method ? CALL_BOUND_METHOD_GENERAL : CALL_PY_GENERAL;
    }
    specialize(instr, opcode);
    return 0;
}


static int
specialize_py_call_kw(PyFunctionObject *func, _Py_CODEUNIT *instr, int nargs,
                   bool bound_method)
{
    _PyCallCache *cache = (_PyCallCache *)(instr + 1);
    PyCodeObject *code = (PyCodeObject *)func->func_code;
    int kind = function_kind(code);
    /* Don't specialize if PEP 523 is active */
    if (!_PyInterpreterState_IsSpecializationEnabled(_PyInterpreterState_GET())) {
        SPECIALIZATION_FAIL(CALL, SPEC_FAIL_CALL_PEP_523);
        return -1;
    }
    if (func->vectorcall != _PyFunction_Vectorcall) {
        SPECIALIZATION_FAIL(CALL, SPEC_FAIL_CALL_VECTORCALL);
        return -1;
    }
    if (kind == SPEC_FAIL_CODE_NOT_OPTIMIZED) {
        SPECIALIZATION_FAIL(CALL, SPEC_FAIL_CODE_NOT_OPTIMIZED);
        return -1;
    }
    int version = _PyFunction_GetVersionForCurrentState(func);
    if (!_PyFunction_IsVersionValid(version)) {
        SPECIALIZATION_FAIL(CALL, SPEC_FAIL_OUT_OF_VERSIONS);
        return -1;
    }
    write_u32(cache->func_version, version);
    specialize(instr, bound_method ? CALL_KW_BOUND_METHOD : CALL_KW_PY);
    return 0;
}

static int
specialize_c_call(PyObject *callable, _Py_CODEUNIT *instr, int nargs)
{
    if (PyCFunction_GET_FUNCTION(callable) == NULL) {
        SPECIALIZATION_FAIL(CALL, SPEC_FAIL_OTHER);
        return 1;
    }
    switch (PyCFunction_GET_FLAGS(callable) & _Py_METH_CALL_FLAGS) {
        case METH_O: {
            if (nargs != 1) {
                SPECIALIZATION_FAIL(CALL, SPEC_FAIL_WRONG_NUMBER_ARGUMENTS);
                return 1;
            }
            /* len(o) */
            PyInterpreterState *interp = _PyInterpreterState_GET();
            if (callable == interp->callable_cache.len && instr->op.arg == 1) {
                specialize(instr, CALL_LEN);
                return 0;
            }
            specialize(instr, CALL_BUILTIN_O);
            return 0;
        }
        case METH_FASTCALL: {
            if (nargs == 2) {
                /* isinstance(o1, o2) */
                PyInterpreterState *interp = _PyInterpreterState_GET();
                if (callable == interp->callable_cache.isinstance && instr->op.arg == 2) {
                    specialize(instr, CALL_ISINSTANCE);
                    return 0;
                }
            }
            specialize(instr, CALL_BUILTIN_FAST);
            return 0;
        }
        case METH_FASTCALL | METH_KEYWORDS: {
            specialize(instr, CALL_BUILTIN_FAST_WITH_KEYWORDS);
            return 0;
        }
        default:
            specialize(instr, CALL_NON_PY_GENERAL);
            return 0;
    }
}

Py_NO_INLINE void
_Py_Specialize_Call(_PyStackRef callable_st, _PyStackRef self_or_null_st, _Py_CODEUNIT *instr, int nargs)
{
    PyObject *callable = PyStackRef_AsPyObjectBorrow(callable_st);

    assert(ENABLE_SPECIALIZATION);
    assert(_PyOpcode_Caches[CALL] == INLINE_CACHE_ENTRIES_CALL);
    assert(_Py_OPCODE(*instr) != INSTRUMENTED_CALL);
    int fail;
    if (PyCFunction_CheckExact(callable)) {
        fail = specialize_c_call(callable, instr, nargs);
    }
    else if (PyFunction_Check(callable)) {
        fail = specialize_py_call((PyFunctionObject *)callable, instr, nargs, false);
    }
    else if (PyType_Check(callable)) {
        fail = specialize_class_call(callable, instr, nargs);
    }
    else if (Py_IS_TYPE(callable, &PyMethodDescr_Type)) {
        PyObject *self_or_null = PyStackRef_AsPyObjectBorrow(self_or_null_st);
        fail = specialize_method_descriptor((PyMethodDescrObject *)callable,
                                            self_or_null, instr, nargs);
    }
    else if (PyMethod_Check(callable)) {
        PyObject *func = ((PyMethodObject *)callable)->im_func;
        if (PyFunction_Check(func)) {
            fail = specialize_py_call((PyFunctionObject *)func, instr, nargs, true);
        }
        else {
            SPECIALIZATION_FAIL(CALL, SPEC_FAIL_CALL_BOUND_METHOD);
            fail = -1;
        }
    }
    else {
        specialize(instr, CALL_NON_PY_GENERAL);
        fail = 0;
    }
    if (fail) {
        unspecialize(instr);
    }
}

Py_NO_INLINE void
_Py_Specialize_CallKw(_PyStackRef callable_st, _Py_CODEUNIT *instr, int nargs)
{
    PyObject *callable = PyStackRef_AsPyObjectBorrow(callable_st);

    assert(ENABLE_SPECIALIZATION);
    assert(_PyOpcode_Caches[CALL_KW] == INLINE_CACHE_ENTRIES_CALL_KW);
    assert(_Py_OPCODE(*instr) != INSTRUMENTED_CALL_KW);
    int fail;
    if (PyFunction_Check(callable)) {
        fail = specialize_py_call_kw((PyFunctionObject *)callable, instr, nargs, false);
    }
    else if (PyMethod_Check(callable)) {
        PyObject *func = ((PyMethodObject *)callable)->im_func;
        if (PyFunction_Check(func)) {
            fail = specialize_py_call_kw((PyFunctionObject *)func, instr, nargs, true);
        }
        else {
            SPECIALIZATION_FAIL(CALL_KW, SPEC_FAIL_CALL_BOUND_METHOD);
            fail = -1;
        }
    }
    else {
        specialize(instr, CALL_KW_NON_PY);
        fail = 0;
    }
    if (fail) {
        unspecialize(instr);
    }
}

#ifdef Py_STATS
static int
binary_op_fail_kind(int oparg, PyObject *lhs, PyObject *rhs)
{
    switch (oparg) {
        case NB_ADD:
        case NB_INPLACE_ADD:
            if (!Py_IS_TYPE(lhs, Py_TYPE(rhs))) {
                return SPEC_FAIL_BINARY_OP_ADD_DIFFERENT_TYPES;
            }
            return SPEC_FAIL_BINARY_OP_ADD_OTHER;
        case NB_AND:
        case NB_INPLACE_AND:
            if (!Py_IS_TYPE(lhs, Py_TYPE(rhs))) {
                return SPEC_FAIL_BINARY_OP_AND_DIFFERENT_TYPES;
            }
            if (PyLong_CheckExact(lhs)) {
                return SPEC_FAIL_BINARY_OP_AND_INT;
            }
            return SPEC_FAIL_BINARY_OP_AND_OTHER;
        case NB_FLOOR_DIVIDE:
        case NB_INPLACE_FLOOR_DIVIDE:
            return SPEC_FAIL_BINARY_OP_FLOOR_DIVIDE;
        case NB_LSHIFT:
        case NB_INPLACE_LSHIFT:
            return SPEC_FAIL_BINARY_OP_LSHIFT;
        case NB_MATRIX_MULTIPLY:
        case NB_INPLACE_MATRIX_MULTIPLY:
            return SPEC_FAIL_BINARY_OP_MATRIX_MULTIPLY;
        case NB_MULTIPLY:
        case NB_INPLACE_MULTIPLY:
            if (!Py_IS_TYPE(lhs, Py_TYPE(rhs))) {
                return SPEC_FAIL_BINARY_OP_MULTIPLY_DIFFERENT_TYPES;
            }
            return SPEC_FAIL_BINARY_OP_MULTIPLY_OTHER;
        case NB_OR:
        case NB_INPLACE_OR:
            if (!Py_IS_TYPE(lhs, Py_TYPE(rhs))) {
                return SPEC_FAIL_BINARY_OP_OR_DIFFERENT_TYPES;
            }
            if (PyLong_CheckExact(lhs)) {
                return SPEC_FAIL_BINARY_OP_OR_INT;
            }
            return SPEC_FAIL_BINARY_OP_OR;
        case NB_POWER:
        case NB_INPLACE_POWER:
            return SPEC_FAIL_BINARY_OP_POWER;
        case NB_REMAINDER:
        case NB_INPLACE_REMAINDER:
            return SPEC_FAIL_BINARY_OP_REMAINDER;
        case NB_RSHIFT:
        case NB_INPLACE_RSHIFT:
            return SPEC_FAIL_BINARY_OP_RSHIFT;
        case NB_SUBTRACT:
        case NB_INPLACE_SUBTRACT:
            if (!Py_IS_TYPE(lhs, Py_TYPE(rhs))) {
                return SPEC_FAIL_BINARY_OP_SUBTRACT_DIFFERENT_TYPES;
            }
            return SPEC_FAIL_BINARY_OP_SUBTRACT_OTHER;
        case NB_TRUE_DIVIDE:
        case NB_INPLACE_TRUE_DIVIDE:
            if (!Py_IS_TYPE(lhs, Py_TYPE(rhs))) {
                return SPEC_FAIL_BINARY_OP_TRUE_DIVIDE_DIFFERENT_TYPES;
            }
            if (PyFloat_CheckExact(lhs)) {
                return SPEC_FAIL_BINARY_OP_TRUE_DIVIDE_FLOAT;
            }
            return SPEC_FAIL_BINARY_OP_TRUE_DIVIDE_OTHER;
        case NB_XOR:
        case NB_INPLACE_XOR:
            if (!Py_IS_TYPE(lhs, Py_TYPE(rhs))) {
                return SPEC_FAIL_BINARY_OP_XOR_DIFFERENT_TYPES;
            }
            if (PyLong_CheckExact(lhs)) {
                return SPEC_FAIL_BINARY_OP_XOR_INT;
            }
            return SPEC_FAIL_BINARY_OP_XOR;
        case NB_SUBSCR:
            if (PyList_CheckExact(lhs)) {
                if (PyLong_CheckExact(rhs) && !_PyLong_IsNonNegativeCompact((PyLongObject *)rhs)) {
                    return SPEC_FAIL_OUT_OF_RANGE;
                }
                if (PySlice_Check(rhs)) {
                    return SPEC_FAIL_BINARY_OP_SUBSCR_LIST_SLICE;
                }
            }
            if (PyTuple_CheckExact(lhs)) {
                if (PyLong_CheckExact(rhs) && !_PyLong_IsNonNegativeCompact((PyLongObject *)rhs)) {
                    return SPEC_FAIL_OUT_OF_RANGE;
                }
                if (PySlice_Check(rhs)) {
                    return SPEC_FAIL_BINARY_OP_SUBSCR_TUPLE_SLICE;
                }
            }
            if (PyUnicode_CheckExact(lhs)) {
                if (PyLong_CheckExact(rhs) && !_PyLong_IsNonNegativeCompact((PyLongObject *)rhs)) {
                    return SPEC_FAIL_OUT_OF_RANGE;
                }
                if (PySlice_Check(rhs)) {
                    return SPEC_FAIL_BINARY_OP_SUBSCR_STRING_SLICE;
                }
            }
            unsigned int tp_version;
            PyTypeObject *container_type = Py_TYPE(lhs);
            PyObject *descriptor = _PyType_LookupRefAndVersion(container_type, &_Py_ID(__getitem__), &tp_version);
            if (descriptor && Py_TYPE(descriptor) == &PyFunction_Type) {
                if (!(container_type->tp_flags & Py_TPFLAGS_HEAPTYPE)) {
                    Py_DECREF(descriptor);
                    return SPEC_FAIL_BINARY_OP_SUBSCR_NOT_HEAP_TYPE;
                }
                PyFunctionObject *func = (PyFunctionObject *)descriptor;
                PyCodeObject *fcode = (PyCodeObject *)func->func_code;
                int kind = function_kind(fcode);
                if (kind != SIMPLE_FUNCTION) {
                    Py_DECREF(descriptor);
                    return kind;
                }
                if (fcode->co_argcount != 2) {
                    Py_DECREF(descriptor);
                    return SPEC_FAIL_WRONG_NUMBER_ARGUMENTS;
                }

                if (!_PyInterpreterState_IsSpecializationEnabled(_PyInterpreterState_GET())) {
                    /* Don't specialize if PEP 523 is active */
                    Py_DECREF(descriptor);
                    return SPEC_FAIL_OTHER;
                }
            }
            Py_XDECREF(descriptor);

            if (PyObject_TypeCheck(lhs, &PyDictProxy_Type)) {
                return SPEC_FAIL_BINARY_OP_SUBSCR_MAPPINGPROXY;
            }

            if (PyObject_TypeCheck(lhs, &PyBytes_Type)) {
                return SPEC_FAIL_BINARY_OP_SUBSCR_BYTES;
            }

            if (PyObject_TypeCheck(lhs, &PyRange_Type)) {
                return SPEC_FAIL_BINARY_OP_SUBSCR_RANGE;
            }

            if (strcmp(container_type->tp_name, "array.array") == 0) {
                return SPEC_FAIL_BINARY_OP_SUBSCR_ARRAY;
            }

            if (strcmp(container_type->tp_name, "re.Match") == 0) {
                return SPEC_FAIL_BINARY_OP_SUBSCR_RE_MATCH;
            }

            if (strcmp(container_type->tp_name, "collections.deque") == 0) {
                return SPEC_FAIL_BINARY_OP_SUBSCR_DEQUE;
            }

            if (strcmp(_PyType_Name(container_type), "EnumDict") == 0) {
                return SPEC_FAIL_BINARY_OP_SUBSCR_ENUMDICT;
            }

            if (strcmp(container_type->tp_name, "StackSummary") == 0) {
                return SPEC_FAIL_BINARY_OP_SUBSCR_STACKSUMMARY;
            }

            if (strcmp(container_type->tp_name, "collections.defaultdict") == 0) {
                return SPEC_FAIL_BINARY_OP_SUBSCR_DEFAULTDICT;
            }

            if (strcmp(container_type->tp_name, "Counter") == 0) {
                return SPEC_FAIL_BINARY_OP_SUBSCR_COUNTER;
            }

            if (strcmp(container_type->tp_name, "collections.OrderedDict") == 0) {
                return SPEC_FAIL_BINARY_OP_SUBSCR_ORDEREDDICT;
            }

            if (strcmp(container_type->tp_name, "time.struct_time") == 0) {
                return SPEC_FAIL_BINARY_OP_SUBSCR_STRUCTTIME;
            }

            if (PySlice_Check(rhs)) {
                return SPEC_FAIL_BINARY_OP_SUBSCR_OTHER_SLICE;
            }
            return SPEC_FAIL_BINARY_OP_SUBSCR;
    }
    Py_UNREACHABLE();
}
#endif

/** Binary Op Specialization Extensions */

/* long-long */

static inline int
is_compactlong(PyObject *v)
{
#if PYLONG_BITS_IN_DIGIT == 30 && defined(__SIZEOF_INT128__)
    return PyLong_CheckExact(v) &&
           ((PyLongObject *)v)->long_value.lv_tag < (3 << _PyLong_NON_SIZE_BITS);
#else
    return PyLong_CheckExact(v) &&
           _PyLong_IsCompact((PyLongObject *)v);
#endif
}

#define SEQ_INT_MULTIPLY_ACTION(NAME, REPEAT, SEQ, COUNT) \
    static PyObject * \
    (NAME)(PyObject *lhs, PyObject *rhs) \
    { \
        Py_ssize_t count = PyLong_AsSsize_t(COUNT); \
        if (count == -1 && PyErr_Occurred()) { \
            return NULL; \
        } \
        return REPEAT(SEQ, count); \
    }
SEQ_INT_MULTIPLY_ACTION(str_int_multiply,   _PyUnicode_Repeat, lhs, rhs)
SEQ_INT_MULTIPLY_ACTION(int_str_multiply,   _PyUnicode_Repeat, rhs, lhs)
SEQ_INT_MULTIPLY_ACTION(bytes_int_multiply, _PyBytes_Repeat,   lhs, rhs)
SEQ_INT_MULTIPLY_ACTION(int_bytes_multiply, _PyBytes_Repeat,   rhs, lhs)
SEQ_INT_MULTIPLY_ACTION(tuple_int_multiply, _PyTuple_Repeat,   lhs, rhs)
SEQ_INT_MULTIPLY_ACTION(int_tuple_multiply, _PyTuple_Repeat,   rhs, lhs)
#undef SEQ_INT_MULTIPLY_ACTION

static int
nonzero_compactlongs_guard(PyObject *lhs, PyObject *rhs)
{
    return (is_compactlong(lhs) && is_compactlong(rhs) &&
            !_PyLong_IsZero((PyLongObject *)rhs));
}

static inline Py_ALWAYS_INLINE PyObject *
compactlong_from_ssize_t(Py_ssize_t val)
{
    if (_PY_IS_SMALL_INT(val)) {
        return (PyObject *)&_PyLong_SMALL_INTS[_PY_NSMALLNEGINTS + val];
    }
    if (((twodigits)val + PyLong_MASK) < ((twodigits)PyLong_MASK + PyLong_BASE)) {
        PyLongObject *v = _Py_FREELIST_POP(PyLongObject, ints);
        if (__builtin_expect(v != NULL, 1)) {
            _PyLong_SetSignAndDigitCount(v, val < 0 ? -1 : 1, 1);
            v->long_value.ob_digit[0] = (digit)(val < 0 ? -(twodigits)val : (twodigits)val);
            return (PyObject *)v;
        }
    }
    return PyLong_FromSsize_t(val);
}

static inline Py_ALWAYS_INLINE PyObject *
long_from_stwodigits_fast(stwodigits val)
{
    if (_PY_IS_SMALL_INT(val)) {
        return (PyObject *)&_PyLong_SMALL_INTS[_PY_NSMALLNEGINTS + val];
    }
    twodigits abs_val = val < 0 ? 0U - (twodigits)val : (twodigits)val;
    if (__builtin_expect((abs_val >> (2 * PyLong_SHIFT)) == 0, 1)) {
        PyLongObject *v = _Py_FREELIST_POP(PyLongObject, ints);
        if (__builtin_expect(v != NULL, 1)) {
            int sign = val < 0 ? -1 : 1;
            if ((abs_val >> PyLong_SHIFT) == 0) {
                _PyLong_SetSignAndDigitCount(v, sign, 1);
                v->long_value.ob_digit[0] = (digit)abs_val;
            }
            else {
                _PyLong_SetSignAndDigitCount(v, sign, 2);
                v->long_value.ob_digit[0] = (digit)(abs_val & PyLong_MASK);
                v->long_value.ob_digit[1] = (digit)(abs_val >> PyLong_SHIFT);
            }
            return (PyObject *)v;
        }
    }
    return PyLong_FromSsize_t((Py_ssize_t)val);
}

static inline Py_ALWAYS_INLINE stwodigits
long_as_stwodigits_fast(const PyLongObject *op)
{
    assert(op->long_value.lv_tag < (3 << _PyLong_NON_SIZE_BITS));
    if (__builtin_expect(_PyLong_IsCompact(op), 1)) {
        return _PyLong_CompactValue(op);
    }
    twodigits mag = ((twodigits)op->long_value.ob_digit[1] << PyLong_SHIFT) |
                    op->long_value.ob_digit[0];
    return (op->long_value.lv_tag & _PyLong_SIGN_MASK) == 0
           ? (stwodigits)mag
           : -(stwodigits)mag;
}

static inline Py_ALWAYS_INLINE PyObject *
float_from_double_fast(double val)
{
    PyFloatObject *op = _Py_FREELIST_POP(PyFloatObject, floats);
    if (__builtin_expect(op != NULL, 1)) {
        op->ob_fval = val;
        return (PyObject *)op;
    }
    return PyFloat_FromDouble(val);
}

static PyObject *
compactlongs_floor_div(PyObject *lhs, PyObject *rhs)
{
#if PYLONG_BITS_IN_DIGIT == 30 && defined(__SIZEOF_INT128__)
    stwodigits lhs_val = long_as_stwodigits_fast((PyLongObject *)lhs);
    stwodigits rhs_val = long_as_stwodigits_fast((PyLongObject *)rhs);
    stwodigits q = lhs_val / rhs_val;
    stwodigits r = lhs_val % rhs_val;
    if (r != 0 && ((lhs_val ^ rhs_val) < 0)) {
        q -= 1;
    }
    return long_from_stwodigits_fast(q);
#else
    Py_ssize_t lhs_val = _PyLong_CompactValue((PyLongObject *)lhs);
    Py_ssize_t rhs_val = _PyLong_CompactValue((PyLongObject *)rhs);
    Py_ssize_t q = lhs_val / rhs_val;
    Py_ssize_t r = lhs_val % rhs_val;
    if (r != 0 && ((lhs_val ^ rhs_val) < 0)) {
        q -= 1;
    }
    return compactlong_from_ssize_t(q);
#endif
}

static PyObject *
compactlongs_modulo(PyObject *lhs, PyObject *rhs)
{
#if PYLONG_BITS_IN_DIGIT == 30 && defined(__SIZEOF_INT128__)
    stwodigits lhs_val = long_as_stwodigits_fast((PyLongObject *)lhs);
    stwodigits rhs_val = long_as_stwodigits_fast((PyLongObject *)rhs);
    stwodigits r = lhs_val % rhs_val;
    if (r != 0 && ((lhs_val ^ rhs_val) < 0)) {
        r += rhs_val;
    }
    return long_from_stwodigits_fast(r);
#else
    Py_ssize_t lhs_val = _PyLong_CompactValue((PyLongObject *)lhs);
    Py_ssize_t rhs_val = _PyLong_CompactValue((PyLongObject *)rhs);
    Py_ssize_t r = lhs_val % rhs_val;
    if (r != 0 && ((lhs_val ^ rhs_val) < 0)) {
        r += rhs_val;
    }
    return compactlong_from_ssize_t(r);
#endif
}

/* float-long */

static inline int
float_compactlong_guard(PyObject *lhs, PyObject *rhs)
{
    return (
        PyFloat_CheckExact(lhs) &&
        !isnan(PyFloat_AS_DOUBLE(lhs)) &&
        PyLong_CheckExact(rhs) &&
        _PyLong_IsCompact((PyLongObject *)rhs)
    );
}

static inline int
nonzero_float_compactlong_guard(PyObject *lhs, PyObject *rhs)
{
    return (
        float_compactlong_guard(lhs, rhs) && !_PyLong_IsZero((PyLongObject*)rhs)
    );
}

#define FLOAT_LONG_ACTION(NAME, OP) \
    static PyObject * \
    (NAME)(PyObject *lhs, PyObject *rhs) \
    { \
        double lhs_val = PyFloat_AS_DOUBLE(lhs); \
        Py_ssize_t rhs_val = _PyLong_CompactValue((PyLongObject *)rhs); \
        return float_from_double_fast(lhs_val OP rhs_val); \
    }
FLOAT_LONG_ACTION(float_compactlong_add, +)
FLOAT_LONG_ACTION(float_compactlong_subtract, -)
FLOAT_LONG_ACTION(float_compactlong_multiply, *)
FLOAT_LONG_ACTION(float_compactlong_true_div, /)
#undef FLOAT_LONG_ACTION

/*  long-float */

static inline int
compactlong_float_guard(PyObject *lhs, PyObject *rhs)
{
    return (
        PyLong_CheckExact(lhs) &&
        _PyLong_IsCompact((PyLongObject *)lhs) &&
        PyFloat_CheckExact(rhs) &&
        !isnan(PyFloat_AS_DOUBLE(rhs))
    );
}

static inline int
nonzero_compactlong_float_guard(PyObject *lhs, PyObject *rhs)
{
    return (
        compactlong_float_guard(lhs, rhs) && PyFloat_AS_DOUBLE(rhs) != 0.0
    );
}

#define LONG_FLOAT_ACTION(NAME, OP) \
    static PyObject * \
    (NAME)(PyObject *lhs, PyObject *rhs) \
    { \
        double rhs_val = PyFloat_AS_DOUBLE(rhs); \
        Py_ssize_t lhs_val = _PyLong_CompactValue((PyLongObject *)lhs); \
        return float_from_double_fast(lhs_val OP rhs_val); \
    }
LONG_FLOAT_ACTION(compactlong_float_add, +)
LONG_FLOAT_ACTION(compactlong_float_subtract, -)
LONG_FLOAT_ACTION(compactlong_float_multiply, *)
LONG_FLOAT_ACTION(compactlong_float_true_div, /)
#undef LONG_FLOAT_ACTION

static inline Py_ALWAYS_INLINE PyObject *
ensure_unique_long_result(PyObject *res)
{
    if (__builtin_expect(res == NULL || _Py_IsImmortal(res) || Py_REFCNT(res) == 1, 1)) {
        return res;
    }
    PyLongObject *src = (PyLongObject *)res;
    PyObject *copy = _PyLong_IsCompact(src)
        ? compactlong_from_ssize_t(_PyLong_CompactValue(src))
        : _PyLong_Copy(src);
    Py_DECREF(res);
    return copy;
}

static PyObject *
long_add_fast(PyObject *lhs, PyObject *rhs)
{
    PyLongObject *a = (PyLongObject *)lhs;
    PyLongObject *b = (PyLongObject *)rhs;
    if (_PyLong_BothAreCompact(a, b)) {
        return compactlong_from_ssize_t(
            _PyLong_CompactValue(a) + _PyLong_CompactValue(b));
    }
#if PYLONG_BITS_IN_DIGIT == 30 && defined(__SIZEOF_INT128__)
    if ((a->long_value.lv_tag | b->long_value.lv_tag) < (3 << _PyLong_NON_SIZE_BITS)) {
        stwodigits x = long_as_stwodigits_fast(a) + long_as_stwodigits_fast(b);
        const stwodigits max_2digit = ((stwodigits)1 << (2 * PyLong_SHIFT)) - 1;
        if (__builtin_expect(x >= -max_2digit && x <= max_2digit, 1)) {
            return long_from_stwodigits_fast(x);
        }
    }
#endif
    return ensure_unique_long_result(PyLong_Type.tp_as_number->nb_add(lhs, rhs));
}

static PyObject *
long_subtract_fast(PyObject *lhs, PyObject *rhs)
{
    PyLongObject *a = (PyLongObject *)lhs;
    PyLongObject *b = (PyLongObject *)rhs;
    if (_PyLong_BothAreCompact(a, b)) {
        return compactlong_from_ssize_t(
            _PyLong_CompactValue(a) - _PyLong_CompactValue(b));
    }
#if PYLONG_BITS_IN_DIGIT == 30 && defined(__SIZEOF_INT128__)
    if ((a->long_value.lv_tag | b->long_value.lv_tag) < (3 << _PyLong_NON_SIZE_BITS)) {
        stwodigits x = long_as_stwodigits_fast(a) - long_as_stwodigits_fast(b);
        const stwodigits max_2digit = ((stwodigits)1 << (2 * PyLong_SHIFT)) - 1;
        if (__builtin_expect(x >= -max_2digit && x <= max_2digit, 1)) {
            return long_from_stwodigits_fast(x);
        }
    }
#endif
    return ensure_unique_long_result(PyLong_Type.tp_as_number->nb_subtract(lhs, rhs));
}

static PyObject *
long_multiply_fast(PyObject *lhs, PyObject *rhs)
{
    PyLongObject *a = (PyLongObject *)lhs;
    PyLongObject *b = (PyLongObject *)rhs;
    if (_PyLong_BothAreCompact(a, b)) {
        return long_from_stwodigits_fast(
            (stwodigits)_PyLong_CompactValue(a) * (stwodigits)_PyLong_CompactValue(b));
    }
#if PYLONG_BITS_IN_DIGIT == 30 && defined(__SIZEOF_INT128__)
    if ((a->long_value.lv_tag | b->long_value.lv_tag) < (3 << _PyLong_NON_SIZE_BITS)) {
        __int128 prod = (__int128)long_as_stwodigits_fast(a) * (__int128)long_as_stwodigits_fast(b);
        const stwodigits max_2digit = ((stwodigits)1 << (2 * PyLong_SHIFT)) - 1;
        if (__builtin_expect(prod >= -max_2digit && prod <= max_2digit, 1)) {
            return long_from_stwodigits_fast((stwodigits)prod);
        }
    }
#endif
    return ensure_unique_long_result(PyLong_Type.tp_as_number->nb_multiply(lhs, rhs));
}

static PyObject *
long_and_fast(PyObject *lhs, PyObject *rhs)
{
    PyLongObject *a = (PyLongObject *)lhs;
    PyLongObject *b = (PyLongObject *)rhs;
    if (_PyLong_BothAreCompact(a, b)) {
        return compactlong_from_ssize_t(
            _PyLong_CompactValue(a) & _PyLong_CompactValue(b));
    }
#if PYLONG_BITS_IN_DIGIT == 30 && defined(__SIZEOF_INT128__)
    if ((a->long_value.lv_tag | b->long_value.lv_tag) < (3 << _PyLong_NON_SIZE_BITS)) {
        return long_from_stwodigits_fast(
            long_as_stwodigits_fast(a) & long_as_stwodigits_fast(b));
    }
#endif
    return ensure_unique_long_result(PyLong_Type.tp_as_number->nb_and(lhs, rhs));
}

static PyObject *
long_or_fast(PyObject *lhs, PyObject *rhs)
{
    PyLongObject *a = (PyLongObject *)lhs;
    PyLongObject *b = (PyLongObject *)rhs;
    if (_PyLong_BothAreCompact(a, b)) {
        return compactlong_from_ssize_t(
            _PyLong_CompactValue(a) | _PyLong_CompactValue(b));
    }
#if PYLONG_BITS_IN_DIGIT == 30 && defined(__SIZEOF_INT128__)
    if ((a->long_value.lv_tag | b->long_value.lv_tag) < (3 << _PyLong_NON_SIZE_BITS)) {
        return long_from_stwodigits_fast(
            long_as_stwodigits_fast(a) | long_as_stwodigits_fast(b));
    }
#endif
    return ensure_unique_long_result(PyLong_Type.tp_as_number->nb_or(lhs, rhs));
}

static PyObject *
long_xor_fast(PyObject *lhs, PyObject *rhs)
{
    PyLongObject *a = (PyLongObject *)lhs;
    PyLongObject *b = (PyLongObject *)rhs;
    if (_PyLong_BothAreCompact(a, b)) {
        return compactlong_from_ssize_t(
            _PyLong_CompactValue(a) ^ _PyLong_CompactValue(b));
    }
#if PYLONG_BITS_IN_DIGIT == 30 && defined(__SIZEOF_INT128__)
    if ((a->long_value.lv_tag | b->long_value.lv_tag) < (3 << _PyLong_NON_SIZE_BITS)) {
        return long_from_stwodigits_fast(
            long_as_stwodigits_fast(a) ^ long_as_stwodigits_fast(b));
    }
#endif
    return ensure_unique_long_result(PyLong_Type.tp_as_number->nb_xor(lhs, rhs));
}

static PyObject *
long_rshift_fast(PyObject *lhs, PyObject *rhs)
{
    PyLongObject *a = (PyLongObject *)lhs;
    PyLongObject *b = (PyLongObject *)rhs;
    if (_PyLong_BothAreCompact(a, b)) {
        Py_ssize_t rval = _PyLong_CompactValue(b);
        if (__builtin_expect((size_t)rval < PyLong_SHIFT, 1)) {
            return compactlong_from_ssize_t(_PyLong_CompactValue(a) >> rval);
        }
    }
#if PYLONG_BITS_IN_DIGIT == 30 && defined(__SIZEOF_INT128__)
    if ((a->long_value.lv_tag | b->long_value.lv_tag) < (3 << _PyLong_NON_SIZE_BITS)) {
        stwodigits rval = long_as_stwodigits_fast(b);
        if (__builtin_expect((size_t)rval < 2 * PyLong_SHIFT, 1)) {
            return long_from_stwodigits_fast(long_as_stwodigits_fast(a) >> rval);
        }
    }
#endif
    return ensure_unique_long_result(PyLong_Type.tp_as_number->nb_rshift(lhs, rhs));
}

static PyObject *
long_lshift_fast(PyObject *lhs, PyObject *rhs)
{
    PyLongObject *a = (PyLongObject *)lhs;
    PyLongObject *b = (PyLongObject *)rhs;
    if (_PyLong_BothAreCompact(a, b)) {
        Py_ssize_t rval = _PyLong_CompactValue(b);
        if (__builtin_expect((size_t)rval < PyLong_SHIFT, 1)) {
            return long_from_stwodigits_fast((stwodigits)_PyLong_CompactValue(a) << rval);
        }
    }
    return ensure_unique_long_result(PyLong_Type.tp_as_number->nb_lshift(lhs, rhs));
}

/* complex & complex-float fast paths */

static inline Py_ALWAYS_INLINE PyObject *
complex_from_doubles_fast(double real, double imag)
{
    PyComplexObject *op = _Py_FREELIST_POP(PyComplexObject, complexes);
    if (__builtin_expect(op != NULL, 1)) {
        op->cval.real = real;
        op->cval.imag = imag;
        return (PyObject *)op;
    }
    Py_complex c = {real, imag};
    return PyComplex_FromCComplex(c);
}

static PyObject *
complex_add_fast(PyObject *lhs, PyObject *rhs)
{
    Py_complex a = ((PyComplexObject *)lhs)->cval;
    Py_complex b = ((PyComplexObject *)rhs)->cval;
    return complex_from_doubles_fast(a.real + b.real, a.imag + b.imag);
}

static PyObject *
complex_sub_fast(PyObject *lhs, PyObject *rhs)
{
    Py_complex a = ((PyComplexObject *)lhs)->cval;
    Py_complex b = ((PyComplexObject *)rhs)->cval;
    return complex_from_doubles_fast(a.real - b.real, a.imag - b.imag);
}

static PyObject *
complex_mul_fast(PyObject *lhs, PyObject *rhs)
{
    Py_complex a = ((PyComplexObject *)lhs)->cval;
    Py_complex b = ((PyComplexObject *)rhs)->cval;
    Py_complex r = _Py_c_prod(a, b);
    return complex_from_doubles_fast(r.real, r.imag);
}

static int
complex_nonzero_guard(PyObject *lhs, PyObject *rhs)
{
    if (!PyComplex_CheckExact(lhs) || !PyComplex_CheckExact(rhs)) {
        return 0;
    }
    Py_complex b = ((PyComplexObject *)rhs)->cval;
    return (b.real != 0.0 || b.imag != 0.0);
}

static PyObject *
complex_div_fast(PyObject *lhs, PyObject *rhs)
{
    Py_complex a = ((PyComplexObject *)lhs)->cval;
    Py_complex b = ((PyComplexObject *)rhs)->cval;
    errno = 0;
    Py_complex r = _Py_c_quot(a, b);
    if (__builtin_expect(errno == EDOM, 0)) {
        PyErr_SetString(PyExc_ZeroDivisionError, "division by zero");
        return NULL;
    }
    return complex_from_doubles_fast(r.real, r.imag);
}

static PyObject *
complex_float_add_fast(PyObject *lhs, PyObject *rhs)
{
    Py_complex a = ((PyComplexObject *)lhs)->cval;
    double b = PyFloat_AS_DOUBLE(rhs);
    return complex_from_doubles_fast(a.real + b, a.imag);
}

static PyObject *
complex_float_sub_fast(PyObject *lhs, PyObject *rhs)
{
    Py_complex a = ((PyComplexObject *)lhs)->cval;
    double b = PyFloat_AS_DOUBLE(rhs);
    return complex_from_doubles_fast(a.real - b, a.imag);
}

static PyObject *
complex_float_mul_fast(PyObject *lhs, PyObject *rhs)
{
    Py_complex a = ((PyComplexObject *)lhs)->cval;
    double b = PyFloat_AS_DOUBLE(rhs);
    return complex_from_doubles_fast(a.real * b, a.imag * b);
}

static int
complex_float_nonzero_guard(PyObject *lhs, PyObject *rhs)
{
    return PyComplex_CheckExact(lhs) && PyFloat_CheckExact(rhs) && PyFloat_AS_DOUBLE(rhs) != 0.0;
}

static PyObject *
complex_float_div_fast(PyObject *lhs, PyObject *rhs)
{
    Py_complex a = ((PyComplexObject *)lhs)->cval;
    double b = PyFloat_AS_DOUBLE(rhs);
    return complex_from_doubles_fast(a.real / b, a.imag / b);
}

static PyObject *
float_complex_add_fast(PyObject *lhs, PyObject *rhs)
{
    double a = PyFloat_AS_DOUBLE(lhs);
    Py_complex b = ((PyComplexObject *)rhs)->cval;
    return complex_from_doubles_fast(a + b.real, b.imag);
}

static PyObject *
float_complex_sub_fast(PyObject *lhs, PyObject *rhs)
{
    double a = PyFloat_AS_DOUBLE(lhs);
    Py_complex b = ((PyComplexObject *)rhs)->cval;
    return complex_from_doubles_fast(a - b.real, -b.imag);
}

static PyObject *
float_complex_mul_fast(PyObject *lhs, PyObject *rhs)
{
    double a = PyFloat_AS_DOUBLE(lhs);
    Py_complex b = ((PyComplexObject *)rhs)->cval;
    return complex_from_doubles_fast(a * b.real, a * b.imag);
}

static int
float_complex_nonzero_guard(PyObject *lhs, PyObject *rhs)
{
    if (!PyFloat_CheckExact(lhs) || !PyComplex_CheckExact(rhs)) {
        return 0;
    }
    Py_complex b = ((PyComplexObject *)rhs)->cval;
    return (b.real != 0.0 || b.imag != 0.0);
}

static PyObject *
float_complex_div_fast(PyObject *lhs, PyObject *rhs)
{
    Py_complex a = {PyFloat_AS_DOUBLE(lhs), 0.0};
    Py_complex b = ((PyComplexObject *)rhs)->cval;
    errno = 0;
    Py_complex r = _Py_c_quot(a, b);
    if (__builtin_expect(errno == EDOM, 0)) {
        PyErr_SetString(PyExc_ZeroDivisionError, "division by zero");
        return NULL;
    }
    return complex_from_doubles_fast(r.real, r.imag);
}

/* Native typed buffer indexing: memoryview (1D & 2D), array.array, bytes, bytearray */

static inline int
mv_format_is_double(const Py_buffer *view)
{
    const char *fmt = view->format;
    if (fmt == NULL || view->itemsize != (Py_ssize_t)sizeof(double)) {
        return 0;
    }
    return (fmt[0] == 'd' && fmt[1] == '\0') ||
           ((fmt[0] == '@' || fmt[0] == '=') && fmt[1] == 'd' && fmt[2] == '\0');
}

static inline int
mv_format_is_int64(const Py_buffer *view)
{
    const char *fmt = view->format;
    if (fmt == NULL || view->itemsize != (Py_ssize_t)sizeof(int64_t)) {
        return 0;
    }
    char c = (fmt[0] == '@' || fmt[0] == '=') ? fmt[1] : fmt[0];
    char end = (fmt[0] == '@' || fmt[0] == '=') ? fmt[2] : fmt[1];
    return end == '\0' && (c == 'q' || (c == 'l' && sizeof(long) == sizeof(int64_t)));
}

static inline int
mv_format_is_uint8(const Py_buffer *view)
{
    const char *fmt = view->format;
    if (view->itemsize != 1) {
        return 0;
    }
    return fmt == NULL ||
           (fmt[0] == 'B' && fmt[1] == '\0') ||
           ((fmt[0] == '@' || fmt[0] == '=') && fmt[1] == 'B' && fmt[2] == '\0');
}

static int
mv1d_double_subscr_guard(PyObject *lhs, PyObject *rhs)
{
    if (!PyMemoryView_Check(lhs) || !is_compactlong(rhs)) {
        return 0;
    }
    PyMemoryViewObject *mv = (PyMemoryViewObject *)lhs;
    if ((mv->flags & (_Py_MEMORYVIEW_RELEASED | _Py_MEMORYVIEW_PIL)) != 0 ||
        mv->view.ndim != 1 || mv->view.suboffsets != NULL ||
        !mv_format_is_double(&mv->view))
    {
        return 0;
    }
    Py_ssize_t idx = _PyLong_CompactValue((PyLongObject *)rhs);
    Py_ssize_t len = mv->view.shape[0];
    if (idx < 0) {
        idx += len;
    }
    return (idx >= 0 && idx < len);
}

static PyObject *
mv1d_double_subscr(PyObject *lhs, PyObject *rhs)
{
    PyMemoryViewObject *mv = (PyMemoryViewObject *)lhs;
    Py_ssize_t idx = _PyLong_CompactValue((PyLongObject *)rhs);
    if (idx < 0) {
        idx += mv->view.shape[0];
    }
    const char *ptr = (const char *)mv->view.buf + idx * mv->view.strides[0];
    double val;
    memcpy(&val, ptr, sizeof(double));
    return float_from_double_fast(val);
}

static int
mv1d_int64_subscr_guard(PyObject *lhs, PyObject *rhs)
{
    if (!PyMemoryView_Check(lhs) || !is_compactlong(rhs)) {
        return 0;
    }
    PyMemoryViewObject *mv = (PyMemoryViewObject *)lhs;
    if ((mv->flags & (_Py_MEMORYVIEW_RELEASED | _Py_MEMORYVIEW_PIL)) != 0 ||
        mv->view.ndim != 1 || mv->view.suboffsets != NULL ||
        !mv_format_is_int64(&mv->view))
    {
        return 0;
    }
    Py_ssize_t idx = _PyLong_CompactValue((PyLongObject *)rhs);
    Py_ssize_t len = mv->view.shape[0];
    if (idx < 0) {
        idx += len;
    }
    return (idx >= 0 && idx < len);
}

static PyObject *
mv1d_int64_subscr(PyObject *lhs, PyObject *rhs)
{
    PyMemoryViewObject *mv = (PyMemoryViewObject *)lhs;
    Py_ssize_t idx = _PyLong_CompactValue((PyLongObject *)rhs);
    if (idx < 0) {
        idx += mv->view.shape[0];
    }
    const char *ptr = (const char *)mv->view.buf + idx * mv->view.strides[0];
    int64_t val;
    memcpy(&val, ptr, sizeof(int64_t));
    return compactlong_from_ssize_t((Py_ssize_t)val);
}

static int
mv1d_uint8_subscr_guard(PyObject *lhs, PyObject *rhs)
{
    if (!PyMemoryView_Check(lhs) || !is_compactlong(rhs)) {
        return 0;
    }
    PyMemoryViewObject *mv = (PyMemoryViewObject *)lhs;
    if ((mv->flags & (_Py_MEMORYVIEW_RELEASED | _Py_MEMORYVIEW_PIL)) != 0 ||
        mv->view.ndim != 1 || mv->view.suboffsets != NULL ||
        !mv_format_is_uint8(&mv->view))
    {
        return 0;
    }
    Py_ssize_t idx = _PyLong_CompactValue((PyLongObject *)rhs);
    Py_ssize_t len = mv->view.shape[0];
    if (idx < 0) {
        idx += len;
    }
    return (idx >= 0 && idx < len);
}

static PyObject *
mv1d_uint8_subscr(PyObject *lhs, PyObject *rhs)
{
    PyMemoryViewObject *mv = (PyMemoryViewObject *)lhs;
    Py_ssize_t idx = _PyLong_CompactValue((PyLongObject *)rhs);
    if (idx < 0) {
        idx += mv->view.shape[0];
    }
    uint8_t val = *((const uint8_t *)mv->view.buf + idx * mv->view.strides[0]);
    return (PyObject *)&_PyLong_SMALL_INTS[_PY_NSMALLNEGINTS + val];
}

static int
mv2d_double_subscr_guard(PyObject *lhs, PyObject *rhs)
{
    if (!PyMemoryView_Check(lhs) || !PyTuple_CheckExact(rhs) || PyTuple_GET_SIZE(rhs) != 2) {
        return 0;
    }
    PyObject *i0 = PyTuple_GET_ITEM(rhs, 0);
    PyObject *i1 = PyTuple_GET_ITEM(rhs, 1);
    if (!is_compactlong(i0) || !is_compactlong(i1)) {
        return 0;
    }
    PyMemoryViewObject *mv = (PyMemoryViewObject *)lhs;
    if ((mv->flags & (_Py_MEMORYVIEW_RELEASED | _Py_MEMORYVIEW_PIL)) != 0 ||
        mv->view.ndim != 2 || mv->view.suboffsets != NULL ||
        !mv_format_is_double(&mv->view))
    {
        return 0;
    }
    Py_ssize_t r = _PyLong_CompactValue((PyLongObject *)i0);
    Py_ssize_t c = _PyLong_CompactValue((PyLongObject *)i1);
    Py_ssize_t nr = mv->view.shape[0];
    Py_ssize_t nc = mv->view.shape[1];
    if (r < 0) {
        r += nr;
    }
    if (c < 0) {
        c += nc;
    }
    return (r >= 0 && r < nr && c >= 0 && c < nc);
}

static PyObject *
mv2d_double_subscr(PyObject *lhs, PyObject *rhs)
{
    PyMemoryViewObject *mv = (PyMemoryViewObject *)lhs;
    Py_ssize_t r = _PyLong_CompactValue((PyLongObject *)PyTuple_GET_ITEM(rhs, 0));
    Py_ssize_t c = _PyLong_CompactValue((PyLongObject *)PyTuple_GET_ITEM(rhs, 1));
    if (r < 0) {
        r += mv->view.shape[0];
    }
    if (c < 0) {
        c += mv->view.shape[1];
    }
    const char *ptr = (const char *)mv->view.buf +
                      r * mv->view.strides[0] +
                      c * mv->view.strides[1];
    double val;
    memcpy(&val, ptr, sizeof(double));
    return float_from_double_fast(val);
}

static int
mv2d_int64_subscr_guard(PyObject *lhs, PyObject *rhs)
{
    if (!PyMemoryView_Check(lhs) || !PyTuple_CheckExact(rhs) || PyTuple_GET_SIZE(rhs) != 2) {
        return 0;
    }
    PyObject *i0 = PyTuple_GET_ITEM(rhs, 0);
    PyObject *i1 = PyTuple_GET_ITEM(rhs, 1);
    if (!is_compactlong(i0) || !is_compactlong(i1)) {
        return 0;
    }
    PyMemoryViewObject *mv = (PyMemoryViewObject *)lhs;
    if ((mv->flags & (_Py_MEMORYVIEW_RELEASED | _Py_MEMORYVIEW_PIL)) != 0 ||
        mv->view.ndim != 2 || mv->view.suboffsets != NULL ||
        !mv_format_is_int64(&mv->view))
    {
        return 0;
    }
    Py_ssize_t r = _PyLong_CompactValue((PyLongObject *)i0);
    Py_ssize_t c = _PyLong_CompactValue((PyLongObject *)i1);
    Py_ssize_t nr = mv->view.shape[0];
    Py_ssize_t nc = mv->view.shape[1];
    if (r < 0) {
        r += nr;
    }
    if (c < 0) {
        c += nc;
    }
    return (r >= 0 && r < nr && c >= 0 && c < nc);
}

static PyObject *
mv2d_int64_subscr(PyObject *lhs, PyObject *rhs)
{
    PyMemoryViewObject *mv = (PyMemoryViewObject *)lhs;
    Py_ssize_t r = _PyLong_CompactValue((PyLongObject *)PyTuple_GET_ITEM(rhs, 0));
    Py_ssize_t c = _PyLong_CompactValue((PyLongObject *)PyTuple_GET_ITEM(rhs, 1));
    if (r < 0) {
        r += mv->view.shape[0];
    }
    if (c < 0) {
        c += mv->view.shape[1];
    }
    const char *ptr = (const char *)mv->view.buf +
                      r * mv->view.strides[0] +
                      c * mv->view.strides[1];
    int64_t val;
    memcpy(&val, ptr, sizeof(int64_t));
    return compactlong_from_ssize_t((Py_ssize_t)val);
}

typedef struct {
    char typecode[3];
    int itemsize;
} _PyArrayDescrPrefix;

typedef struct {
    PyObject_VAR_HEAD
    char *ob_item;
    Py_ssize_t allocated;
    const _PyArrayDescrPrefix *ob_descr;
    PyObject *weakreflist;
    Py_ssize_t ob_exports;
} _PyArrayObjectLayout;

static inline int
is_exact_array_object(PyObject *obj)
{
    PyTypeObject *tp = Py_TYPE(obj);
    return ((tp->tp_flags & Py_TPFLAGS_IMMUTABLETYPE) != 0 &&
            tp->tp_basicsize == (Py_ssize_t)sizeof(_PyArrayObjectLayout) &&
            tp->tp_as_buffer != NULL &&
            tp->tp_name[0] == 'a' &&
            strcmp(tp->tp_name, "array.array") == 0);
}

static int
array_double_subscr_guard(PyObject *lhs, PyObject *rhs)
{
    if (!is_compactlong(rhs) || !is_exact_array_object(lhs)) {
        return 0;
    }
    _PyArrayObjectLayout *ao = (_PyArrayObjectLayout *)lhs;
    if (ao->ob_descr == NULL ||
        ao->ob_descr->typecode[0] != 'd' ||
        ao->ob_descr->typecode[1] != '\0' ||
        ao->ob_descr->itemsize != (int)sizeof(double))
    {
        return 0;
    }
    Py_ssize_t idx = _PyLong_CompactValue((PyLongObject *)rhs);
    Py_ssize_t len = Py_SIZE(ao);
    if (idx < 0) {
        idx += len;
    }
    return (idx >= 0 && idx < len);
}

static PyObject *
array_double_subscr(PyObject *lhs, PyObject *rhs)
{
    _PyArrayObjectLayout *ao = (_PyArrayObjectLayout *)lhs;
    Py_ssize_t idx = _PyLong_CompactValue((PyLongObject *)rhs);
    if (idx < 0) {
        idx += Py_SIZE(ao);
    }
    double val = ((const double *)ao->ob_item)[idx];
    return float_from_double_fast(val);
}

static int
array_int64_subscr_guard(PyObject *lhs, PyObject *rhs)
{
    if (!is_compactlong(rhs) || !is_exact_array_object(lhs)) {
        return 0;
    }
    _PyArrayObjectLayout *ao = (_PyArrayObjectLayout *)lhs;
    if (ao->ob_descr == NULL ||
        ao->ob_descr->typecode[1] != '\0' ||
        ao->ob_descr->itemsize != (int)sizeof(int64_t) ||
        !(ao->ob_descr->typecode[0] == 'q' ||
          (ao->ob_descr->typecode[0] == 'l' && sizeof(long) == sizeof(int64_t))))
    {
        return 0;
    }
    Py_ssize_t idx = _PyLong_CompactValue((PyLongObject *)rhs);
    Py_ssize_t len = Py_SIZE(ao);
    if (idx < 0) {
        idx += len;
    }
    return (idx >= 0 && idx < len);
}

static PyObject *
array_int64_subscr(PyObject *lhs, PyObject *rhs)
{
    _PyArrayObjectLayout *ao = (_PyArrayObjectLayout *)lhs;
    Py_ssize_t idx = _PyLong_CompactValue((PyLongObject *)rhs);
    if (idx < 0) {
        idx += Py_SIZE(ao);
    }
    int64_t val = ((const int64_t *)ao->ob_item)[idx];
    return compactlong_from_ssize_t((Py_ssize_t)val);
}

static int
bytes_int_subscr_guard(PyObject *lhs, PyObject *rhs)
{
    if (!PyBytes_CheckExact(lhs) || !is_compactlong(rhs)) {
        return 0;
    }
    Py_ssize_t idx = _PyLong_CompactValue((PyLongObject *)rhs);
    Py_ssize_t len = PyBytes_GET_SIZE(lhs);
    if (idx < 0) {
        idx += len;
    }
    return (idx >= 0 && idx < len);
}

static PyObject *
bytes_int_subscr(PyObject *lhs, PyObject *rhs)
{
    Py_ssize_t idx = _PyLong_CompactValue((PyLongObject *)rhs);
    if (idx < 0) {
        idx += PyBytes_GET_SIZE(lhs);
    }
    uint8_t val = (uint8_t)PyBytes_AS_STRING(lhs)[idx];
    return (PyObject *)&_PyLong_SMALL_INTS[_PY_NSMALLNEGINTS + val];
}

static int
bytearray_int_subscr_guard(PyObject *lhs, PyObject *rhs)
{
    if (!PyByteArray_CheckExact(lhs) || !is_compactlong(rhs)) {
        return 0;
    }
    Py_ssize_t idx = _PyLong_CompactValue((PyLongObject *)rhs);
    Py_ssize_t len = PyByteArray_GET_SIZE(lhs);
    if (idx < 0) {
        idx += len;
    }
    return (idx >= 0 && idx < len);
}

static PyObject *
bytearray_int_subscr(PyObject *lhs, PyObject *rhs)
{
    Py_ssize_t idx = _PyLong_CompactValue((PyLongObject *)rhs);
    if (idx < 0) {
        idx += PyByteArray_GET_SIZE(lhs);
    }
    uint8_t val = (uint8_t)PyByteArray_AS_STRING(lhs)[idx];
    return (PyObject *)&_PyLong_SMALL_INTS[_PY_NSMALLNEGINTS + val];
}

static _PyBinaryOpSpecializationDescr binaryop_extend_descrs[] = {
    /* long-long bitwise and shift operations (1-digit, 2-digit, and multi-digit fallback) */
    {NB_OR, NULL, long_or_fast, &PyLong_Type, 1, &PyLong_Type, &PyLong_Type},
    {NB_AND, NULL, long_and_fast, &PyLong_Type, 1, &PyLong_Type, &PyLong_Type},
    {NB_XOR, NULL, long_xor_fast, &PyLong_Type, 1, &PyLong_Type, &PyLong_Type},
    {NB_RSHIFT, NULL, long_rshift_fast, &PyLong_Type, 1, &PyLong_Type, &PyLong_Type},
    {NB_LSHIFT, NULL, long_lshift_fast, &PyLong_Type, 1, &PyLong_Type, &PyLong_Type},
    {NB_FLOOR_DIVIDE, nonzero_compactlongs_guard, compactlongs_floor_div, &PyLong_Type, 1, &PyLong_Type, &PyLong_Type},
    {NB_REMAINDER, nonzero_compactlongs_guard, compactlongs_modulo, &PyLong_Type, 1, &PyLong_Type, &PyLong_Type},
    {NB_INPLACE_OR, NULL, long_or_fast, &PyLong_Type, 1, &PyLong_Type, &PyLong_Type},
    {NB_INPLACE_AND, NULL, long_and_fast, &PyLong_Type, 1, &PyLong_Type, &PyLong_Type},
    {NB_INPLACE_XOR, NULL, long_xor_fast, &PyLong_Type, 1, &PyLong_Type, &PyLong_Type},
    {NB_INPLACE_RSHIFT, NULL, long_rshift_fast, &PyLong_Type, 1, &PyLong_Type, &PyLong_Type},
    {NB_INPLACE_LSHIFT, NULL, long_lshift_fast, &PyLong_Type, 1, &PyLong_Type, &PyLong_Type},
    {NB_INPLACE_FLOOR_DIVIDE, nonzero_compactlongs_guard, compactlongs_floor_div, &PyLong_Type, 1, &PyLong_Type, &PyLong_Type},
    {NB_INPLACE_REMAINDER, nonzero_compactlongs_guard, compactlongs_modulo, &PyLong_Type, 1, &PyLong_Type, &PyLong_Type},

    /* float-long arithmetic: guards also check NaN and compactness. */
    {NB_ADD, float_compactlong_guard, float_compactlong_add, &PyFloat_Type, 1, &PyFloat_Type, &PyLong_Type},
    {NB_SUBTRACT, float_compactlong_guard, float_compactlong_subtract, &PyFloat_Type, 1, &PyFloat_Type, &PyLong_Type},
    {NB_TRUE_DIVIDE, nonzero_float_compactlong_guard, float_compactlong_true_div, &PyFloat_Type, 1, &PyFloat_Type, &PyLong_Type},
    {NB_MULTIPLY, float_compactlong_guard, float_compactlong_multiply, &PyFloat_Type, 1, &PyFloat_Type, &PyLong_Type},
    {NB_INPLACE_ADD, float_compactlong_guard, float_compactlong_add, &PyFloat_Type, 1, &PyFloat_Type, &PyLong_Type},
    {NB_INPLACE_SUBTRACT, float_compactlong_guard, float_compactlong_subtract, &PyFloat_Type, 1, &PyFloat_Type, &PyLong_Type},
    {NB_INPLACE_TRUE_DIVIDE, nonzero_float_compactlong_guard, float_compactlong_true_div, &PyFloat_Type, 1, &PyFloat_Type, &PyLong_Type},
    {NB_INPLACE_MULTIPLY, float_compactlong_guard, float_compactlong_multiply, &PyFloat_Type, 1, &PyFloat_Type, &PyLong_Type},

    /* long-float arithmetic: guards also check NaN and compactness. */
    {NB_ADD, compactlong_float_guard, compactlong_float_add, &PyFloat_Type, 1, &PyLong_Type, &PyFloat_Type},
    {NB_SUBTRACT, compactlong_float_guard, compactlong_float_subtract, &PyFloat_Type, 1, &PyLong_Type, &PyFloat_Type},
    {NB_TRUE_DIVIDE, nonzero_compactlong_float_guard, compactlong_float_true_div, &PyFloat_Type, 1, &PyLong_Type, &PyFloat_Type},
    {NB_MULTIPLY, compactlong_float_guard, compactlong_float_multiply, &PyFloat_Type, 1, &PyLong_Type, &PyFloat_Type},
    {NB_INPLACE_ADD, compactlong_float_guard, compactlong_float_add, &PyFloat_Type, 1, &PyLong_Type, &PyFloat_Type},
    {NB_INPLACE_SUBTRACT, compactlong_float_guard, compactlong_float_subtract, &PyFloat_Type, 1, &PyLong_Type, &PyFloat_Type},
    {NB_INPLACE_TRUE_DIVIDE, nonzero_compactlong_float_guard, compactlong_float_true_div, &PyFloat_Type, 1, &PyLong_Type, &PyFloat_Type},
    {NB_INPLACE_MULTIPLY, compactlong_float_guard, compactlong_float_multiply, &PyFloat_Type, 1, &PyLong_Type, &PyFloat_Type},

    /* list-list concatenation: _PyList_Concat always allocates a new list */
    {NB_ADD, NULL, _PyList_Concat, &PyList_Type, 1, &PyList_Type, &PyList_Type},
    /* tuple-tuple concatenation: _PyTuple_Concat has a zero-length shortcut
       that can return one of the operands, so the result is not guaranteed
       to be a freshly allocated object. */
    {NB_ADD, NULL, _PyTuple_Concat, &PyTuple_Type, 0, &PyTuple_Type, &PyTuple_Type},

    /* str * int / int * str: call _PyUnicode_Repeat directly.
       _PyUnicode_Repeat returns the original when n == 1. */
    {NB_MULTIPLY, NULL, str_int_multiply, &PyUnicode_Type, 0, &PyUnicode_Type, &PyLong_Type},
    {NB_MULTIPLY, NULL, int_str_multiply, &PyUnicode_Type, 0, &PyLong_Type, &PyUnicode_Type},
    {NB_INPLACE_MULTIPLY, NULL, str_int_multiply, &PyUnicode_Type, 0, &PyUnicode_Type, &PyLong_Type},
    {NB_INPLACE_MULTIPLY, NULL, int_str_multiply, &PyUnicode_Type, 0, &PyLong_Type, &PyUnicode_Type},

    /* bytes + bytes: bytes_concat may return an operand when one side
       is empty, so result is not always unique. */
    {NB_ADD, NULL, _PyBytes_Concat, &PyBytes_Type, 0, &PyBytes_Type, &PyBytes_Type},
    {NB_INPLACE_ADD, NULL, _PyBytes_Concat, &PyBytes_Type, 0, &PyBytes_Type, &PyBytes_Type},

    /* bytes * int / int * bytes: call _PyBytes_Repeat directly.
       _PyBytes_Repeat returns the original when n == 1. */
    {NB_MULTIPLY, NULL, bytes_int_multiply, &PyBytes_Type, 0, &PyBytes_Type, &PyLong_Type},
    {NB_MULTIPLY, NULL, int_bytes_multiply, &PyBytes_Type, 0, &PyLong_Type, &PyBytes_Type},
    {NB_INPLACE_MULTIPLY, NULL, bytes_int_multiply, &PyBytes_Type, 0, &PyBytes_Type, &PyLong_Type},
    {NB_INPLACE_MULTIPLY, NULL, int_bytes_multiply, &PyBytes_Type, 0, &PyLong_Type, &PyBytes_Type},

    /* tuple * int / int * tuple: call _PyTuple_Repeat directly.
       _PyTuple_Repeat returns the original when n == 1. */
    {NB_MULTIPLY, NULL, tuple_int_multiply, &PyTuple_Type, 0, &PyTuple_Type, &PyLong_Type},
    {NB_MULTIPLY, NULL, int_tuple_multiply, &PyTuple_Type, 0, &PyLong_Type, &PyTuple_Type},
    {NB_INPLACE_MULTIPLY, NULL, tuple_int_multiply, &PyTuple_Type, 0, &PyTuple_Type, &PyLong_Type},
    {NB_INPLACE_MULTIPLY, NULL, int_tuple_multiply, &PyTuple_Type, 0, &PyLong_Type, &PyTuple_Type},

    /* dict | dict */
    {NB_OR, NULL, _PyDict_Or, &PyDict_Type, 1, &PyDict_Type, &PyDict_Type},
    {NB_INPLACE_OR, NULL, _PyDict_IOr, &PyDict_Type, 0, &PyDict_Type, &PyDict_Type},

    /* multi-digit long-long fallback when BINARY_OP_ADD/SUBTRACT/MULTIPLY_INT deopts */
    {NB_ADD, NULL, long_add_fast, &PyLong_Type, 1, &PyLong_Type, &PyLong_Type},
    {NB_SUBTRACT, NULL, long_subtract_fast, &PyLong_Type, 1, &PyLong_Type, &PyLong_Type},
    {NB_MULTIPLY, NULL, long_multiply_fast, &PyLong_Type, 1, &PyLong_Type, &PyLong_Type},
    {NB_INPLACE_ADD, NULL, long_add_fast, &PyLong_Type, 1, &PyLong_Type, &PyLong_Type},
    {NB_INPLACE_SUBTRACT, NULL, long_subtract_fast, &PyLong_Type, 1, &PyLong_Type, &PyLong_Type},
    {NB_INPLACE_MULTIPLY, NULL, long_multiply_fast, &PyLong_Type, 1, &PyLong_Type, &PyLong_Type},

    /* complex-complex arithmetic */
    {NB_ADD, NULL, complex_add_fast, &PyComplex_Type, 1, &PyComplex_Type, &PyComplex_Type},
    {NB_SUBTRACT, NULL, complex_sub_fast, &PyComplex_Type, 1, &PyComplex_Type, &PyComplex_Type},
    {NB_MULTIPLY, NULL, complex_mul_fast, &PyComplex_Type, 1, &PyComplex_Type, &PyComplex_Type},
    {NB_TRUE_DIVIDE, complex_nonzero_guard, complex_div_fast, &PyComplex_Type, 1, &PyComplex_Type, &PyComplex_Type},
    {NB_INPLACE_ADD, NULL, complex_add_fast, &PyComplex_Type, 1, &PyComplex_Type, &PyComplex_Type},
    {NB_INPLACE_SUBTRACT, NULL, complex_sub_fast, &PyComplex_Type, 1, &PyComplex_Type, &PyComplex_Type},
    {NB_INPLACE_MULTIPLY, NULL, complex_mul_fast, &PyComplex_Type, 1, &PyComplex_Type, &PyComplex_Type},
    {NB_INPLACE_TRUE_DIVIDE, complex_nonzero_guard, complex_div_fast, &PyComplex_Type, 1, &PyComplex_Type, &PyComplex_Type},

    /* complex-float & float-complex arithmetic */
    {NB_ADD, NULL, complex_float_add_fast, &PyComplex_Type, 1, &PyComplex_Type, &PyFloat_Type},
    {NB_SUBTRACT, NULL, complex_float_sub_fast, &PyComplex_Type, 1, &PyComplex_Type, &PyFloat_Type},
    {NB_MULTIPLY, NULL, complex_float_mul_fast, &PyComplex_Type, 1, &PyComplex_Type, &PyFloat_Type},
    {NB_TRUE_DIVIDE, complex_float_nonzero_guard, complex_float_div_fast, &PyComplex_Type, 1, &PyComplex_Type, &PyFloat_Type},
    {NB_INPLACE_ADD, NULL, complex_float_add_fast, &PyComplex_Type, 1, &PyComplex_Type, &PyFloat_Type},
    {NB_INPLACE_SUBTRACT, NULL, complex_float_sub_fast, &PyComplex_Type, 1, &PyComplex_Type, &PyFloat_Type},
    {NB_INPLACE_MULTIPLY, NULL, complex_float_mul_fast, &PyComplex_Type, 1, &PyComplex_Type, &PyFloat_Type},
    {NB_INPLACE_TRUE_DIVIDE, complex_float_nonzero_guard, complex_float_div_fast, &PyComplex_Type, 1, &PyComplex_Type, &PyFloat_Type},
    {NB_ADD, NULL, float_complex_add_fast, &PyComplex_Type, 1, &PyFloat_Type, &PyComplex_Type},
    {NB_SUBTRACT, NULL, float_complex_sub_fast, &PyComplex_Type, 1, &PyFloat_Type, &PyComplex_Type},
    {NB_MULTIPLY, NULL, float_complex_mul_fast, &PyComplex_Type, 1, &PyFloat_Type, &PyComplex_Type},
    {NB_TRUE_DIVIDE, float_complex_nonzero_guard, float_complex_div_fast, &PyComplex_Type, 1, &PyFloat_Type, &PyComplex_Type},
    {NB_INPLACE_ADD, NULL, float_complex_add_fast, &PyComplex_Type, 1, &PyFloat_Type, &PyComplex_Type},
    {NB_INPLACE_SUBTRACT, NULL, float_complex_sub_fast, &PyComplex_Type, 1, &PyFloat_Type, &PyComplex_Type},
    {NB_INPLACE_MULTIPLY, NULL, float_complex_mul_fast, &PyComplex_Type, 1, &PyFloat_Type, &PyComplex_Type},
    {NB_INPLACE_TRUE_DIVIDE, float_complex_nonzero_guard, float_complex_div_fast, &PyComplex_Type, 1, &PyFloat_Type, &PyComplex_Type},

    /* native typed buffer indexing: memoryview (1D & 2D), array.array, bytes, bytearray */
    {NB_SUBSCR, mv1d_double_subscr_guard, mv1d_double_subscr, &PyFloat_Type, 1, &PyMemoryView_Type, &PyLong_Type},
    {NB_SUBSCR, mv1d_int64_subscr_guard, mv1d_int64_subscr, &PyLong_Type, 1, &PyMemoryView_Type, &PyLong_Type},
    {NB_SUBSCR, mv1d_uint8_subscr_guard, mv1d_uint8_subscr, &PyLong_Type, 1, &PyMemoryView_Type, &PyLong_Type},
    {NB_SUBSCR, mv2d_double_subscr_guard, mv2d_double_subscr, &PyFloat_Type, 1, &PyMemoryView_Type, &PyTuple_Type},
    {NB_SUBSCR, mv2d_int64_subscr_guard, mv2d_int64_subscr, &PyLong_Type, 1, &PyMemoryView_Type, &PyTuple_Type},
    {NB_SUBSCR, array_double_subscr_guard, array_double_subscr, &PyFloat_Type, 1, NULL, &PyLong_Type},
    {NB_SUBSCR, array_int64_subscr_guard, array_int64_subscr, &PyLong_Type, 1, NULL, &PyLong_Type},
    {NB_SUBSCR, bytes_int_subscr_guard, bytes_int_subscr, &PyLong_Type, 1, &PyBytes_Type, &PyLong_Type},
    {NB_SUBSCR, bytearray_int_subscr_guard, bytearray_int_subscr, &PyLong_Type, 1, &PyByteArray_Type, &PyLong_Type},
};

static PyObject *
binop_oparg_to_dunder_name(int oparg)
{
    switch (oparg) {
        case NB_ADD:              return &_Py_ID(__add__);
        case NB_AND:              return &_Py_ID(__and__);
        case NB_FLOOR_DIVIDE:     return &_Py_ID(__floordiv__);
        case NB_LSHIFT:           return &_Py_ID(__lshift__);
        case NB_MATRIX_MULTIPLY:  return &_Py_ID(__matmul__);
        case NB_MULTIPLY:         return &_Py_ID(__mul__);
        case NB_REMAINDER:        return &_Py_ID(__mod__);
        case NB_OR:               return &_Py_ID(__or__);
        case NB_POWER:            return &_Py_ID(__pow__);
        case NB_RSHIFT:           return &_Py_ID(__rshift__);
        case NB_SUBTRACT:         return &_Py_ID(__sub__);
        case NB_TRUE_DIVIDE:      return &_Py_ID(__truediv__);
        case NB_XOR:              return &_Py_ID(__xor__);
        case NB_INPLACE_ADD:             return &_Py_ID(__iadd__);
        case NB_INPLACE_AND:             return &_Py_ID(__iand__);
        case NB_INPLACE_FLOOR_DIVIDE:    return &_Py_ID(__ifloordiv__);
        case NB_INPLACE_LSHIFT:          return &_Py_ID(__ilshift__);
        case NB_INPLACE_MATRIX_MULTIPLY: return &_Py_ID(__imatmul__);
        case NB_INPLACE_MULTIPLY:        return &_Py_ID(__imul__);
        case NB_INPLACE_REMAINDER:       return &_Py_ID(__imod__);
        case NB_INPLACE_OR:              return &_Py_ID(__ior__);
        case NB_INPLACE_POWER:           return &_Py_ID(__ipow__);
        case NB_INPLACE_RSHIFT:          return &_Py_ID(__irshift__);
        case NB_INPLACE_SUBTRACT:        return &_Py_ID(__isub__);
        case NB_INPLACE_TRUE_DIVIDE:     return &_Py_ID(__itruediv__);
        case NB_INPLACE_XOR:             return &_Py_ID(__ixor__);
        default:                  return NULL;
    }
}

static PyObject *
binop_base_oparg_to_dunder_name(int oparg)
{
    switch (oparg) {
        case NB_INPLACE_ADD:             return &_Py_ID(__add__);
        case NB_INPLACE_AND:             return &_Py_ID(__and__);
        case NB_INPLACE_FLOOR_DIVIDE:    return &_Py_ID(__floordiv__);
        case NB_INPLACE_LSHIFT:          return &_Py_ID(__lshift__);
        case NB_INPLACE_MATRIX_MULTIPLY: return &_Py_ID(__matmul__);
        case NB_INPLACE_MULTIPLY:        return &_Py_ID(__mul__);
        case NB_INPLACE_REMAINDER:       return &_Py_ID(__mod__);
        case NB_INPLACE_OR:              return &_Py_ID(__ior__);
        case NB_INPLACE_POWER:           return &_Py_ID(__pow__);
        case NB_INPLACE_RSHIFT:          return &_Py_ID(__rshift__);
        case NB_INPLACE_SUBTRACT:        return &_Py_ID(__sub__);
        case NB_INPLACE_TRUE_DIVIDE:     return &_Py_ID(__truediv__);
        case NB_INPLACE_XOR:             return &_Py_ID(__xor__);
        default:                         return NULL;
    }
}

static PyObject *
binop_lookup_global(PyFunctionObject *func, PyObject *name)
{
    if (func->func_globals != NULL && PyDict_CheckExact(func->func_globals)) {
        PyObject *v = PyDict_GetItemWithError(func->func_globals, name);
        if (v != NULL) {
            return v;
        }
        if (PyErr_Occurred()) {
            PyErr_Clear();
            return NULL;
        }
    }
    if (func->func_builtins != NULL && PyDict_CheckExact(func->func_builtins)) {
        PyObject *v = PyDict_GetItemWithError(func->func_builtins, name);
        if (v != NULL) {
            return v;
        }
        if (PyErr_Occurred()) {
            PyErr_Clear();
            return NULL;
        }
    }
    return NULL;
}

static int
binop_range_safe_from_notimplemented(PyFunctionObject *func, PyCodeObject *fcode,
                                     int start_idx, int end_idx, int ni_name_idx)
{
    _Py_CODEUNIT *code = _PyCode_CODE(fcode);
    int nnames = (int)PyTuple_GET_SIZE(fcode->co_names);
    for (int i = start_idx; i < end_idx; ) {
        uint8_t raw_op = FT_ATOMIC_LOAD_UINT8_RELAXED(code[i].op.code);
        uint8_t op = _PyOpcode_Deopt[raw_op];
        int oparg = code[i].op.arg;
        while (op == EXTENDED_ARG && i + 1 < end_idx) {
            i++;
            raw_op = FT_ATOMIC_LOAD_UINT8_RELAXED(code[i].op.code);
            op = _PyOpcode_Deopt[raw_op];
            oparg = (oparg << 8) | code[i].op.arg;
        }
        int step = 1 + _PyOpcode_Caches[op];
        if (op == LOAD_GLOBAL) {
            int name_idx = oparg >> 1;
            if (name_idx == ni_name_idx) {
                return 0;
            }
            if (name_idx >= 0 && name_idx < nnames) {
                PyObject *g = binop_lookup_global(func, PyTuple_GET_ITEM(fcode->co_names, name_idx));
                if (g == NULL || g == Py_NotImplemented ||
                    !(PyType_Check(g) || PyCFunction_Check(g) || PyModule_Check(g)))
                {
                    return 0;
                }
            }
        }
        else if (op == CALL_FUNCTION_EX || op == SEND || op == YIELD_VALUE) {
            return 0;
        }
        i += step;
    }
    return 1;
}

static int
binop_next_inst(const _Py_CODEUNIT *code, int code_len, int i, uint8_t *op_out, int *oparg_out)
{
    while (i < code_len) {
        uint8_t raw_op = FT_ATOMIC_LOAD_UINT8_RELAXED(code[i].op.code);
        uint8_t op = _PyOpcode_Deopt[raw_op];
        int oparg = code[i].op.arg;
        while (op == EXTENDED_ARG && i + 1 < code_len) {
            i++;
            raw_op = FT_ATOMIC_LOAD_UINT8_RELAXED(code[i].op.code);
            op = _PyOpcode_Deopt[raw_op];
            oparg = (oparg << 8) | code[i].op.arg;
        }
        int next_i = i + 1 + _PyOpcode_Caches[op];
        if (op == RESUME || op == NOP || op == NOT_TAKEN) {
            i = next_i;
            continue;
        }
        *op_out = op;
        *oparg_out = oparg;
        return next_i;
    }
    return -1;
}

static int
binop_dunder_safe_from_notimplemented(PyFunctionObject *func, PyCodeObject *fcode,
                                      PyTypeObject *rhs_tp,
                                      int *out_start, int *out_end)
{
    if (fcode->co_nfreevars > 0 || fcode->co_ncellvars > 0 || func->func_closure != NULL) {
        return 0;
    }
    Py_ssize_t nconsts = PyTuple_GET_SIZE(fcode->co_consts);
    for (Py_ssize_t i = 0; i < nconsts; i++) {
        if (PyTuple_GET_ITEM(fcode->co_consts, i) == Py_NotImplemented) {
            return 0;
        }
    }
    int ni_name_idx = -1;
    int isi_name_idx = -1;
    Py_ssize_t nnames = PyTuple_GET_SIZE(fcode->co_names);
    for (Py_ssize_t i = 0; i < nnames; i++) {
        PyObject *nm = PyTuple_GET_ITEM(fcode->co_names, i);
        if (PyUnicode_CheckExact(nm)) {
            if (_PyUnicode_EqualToASCIIString(nm, "NotImplemented")) {
                ni_name_idx = (int)i;
            }
            else if (_PyUnicode_EqualToASCIIString(nm, "isinstance")) {
                isi_name_idx = (int)i;
            }
        }
    }
    int code_len = (int)Py_SIZE(fcode);
    if (ni_name_idx < 0 && isi_name_idx < 0) {
        if (!binop_range_safe_from_notimplemented(func, fcode, 0, code_len, -1)) {
            return 0;
        }
        *out_start = 0;
        *out_end = code_len;
        return 1;
    }
    if (isi_name_idx < 0) {
        return 0;
    }
    PyObject *isi_obj = binop_lookup_global(func, PyTuple_GET_ITEM(fcode->co_names, isi_name_idx));
    if (isi_obj == NULL || !PyCFunction_Check(isi_obj)) {
        return 0;
    }

    const _Py_CODEUNIT *code = _PyCode_CODE(fcode);
    int cur = 0;
    for (int branch = 0; branch < 4 && cur >= 0 && cur < code_len; branch++) {
        int branch_head = cur;
        uint8_t op = 0;
        int oparg = 0;
        cur = binop_next_inst(code, code_len, cur, &op, &oparg);
        if (cur < 0) {
            break;
        }
        if (op != LOAD_GLOBAL || (oparg >> 1) != isi_name_idx) {
            if (branch > 0 &&
                binop_range_safe_from_notimplemented(func, fcode, branch_head, code_len, ni_name_idx))
            {
                *out_start = branch_head;
                *out_end = code_len;
                return 1;
            }
            break;
        }
        cur = binop_next_inst(code, code_len, cur, &op, &oparg);
        if (cur < 0 || (op != LOAD_FAST && op != LOAD_FAST_BORROW) || oparg != 1) {
            return 0;
        }
        int matched = 0;
        int ntypes = 0;
        while (ntypes < 4) {
            cur = binop_next_inst(code, code_len, cur, &op, &oparg);
            if (cur < 0) {
                return 0;
            }
            if (op == LOAD_GLOBAL) {
                int tidx = oparg >> 1;
                if (tidx < 0 || tidx >= nnames) {
                    return 0;
                }
                PyObject *tobj = binop_lookup_global(func, PyTuple_GET_ITEM(fcode->co_names, tidx));
                if (tobj == NULL || !PyType_Check(tobj)) {
                    return 0;
                }
                if (PyType_IsSubtype(rhs_tp, (PyTypeObject *)tobj)) {
                    matched = 1;
                }
                ntypes++;
            }
            else if (op == BUILD_TUPLE && oparg == ntypes && ntypes >= 2) {
                cur = binop_next_inst(code, code_len, cur, &op, &oparg);
                break;
            }
            else if (op == CALL && ntypes == 1) {
                break;
            }
            else {
                return 0;
            }
        }
        if (cur < 0 || op != CALL || oparg != 2) {
            return 0;
        }
        cur = binop_next_inst(code, code_len, cur, &op, &oparg);
        if (cur < 0) {
            return 0;
        }
        if (op == TO_BOOL) {
            cur = binop_next_inst(code, code_len, cur, &op, &oparg);
            if (cur < 0) {
                return 0;
            }
        }
        if (op == POP_JUMP_IF_TRUE) {
            int target_i = cur + oparg;
            if (!matched || target_i <= cur || target_i >= code_len) {
                return 0;
            }
            if (!binop_range_safe_from_notimplemented(func, fcode, target_i, code_len, ni_name_idx)) {
                return 0;
            }
            *out_start = target_i;
            *out_end = code_len;
            return 1;
        }
        else if (op == POP_JUMP_IF_FALSE) {
            int target_i = cur + oparg;
            if (target_i <= cur || target_i > code_len) {
                return 0;
            }
            if (matched) {
                uint8_t prev_op = _PyOpcode_Deopt[FT_ATOMIC_LOAD_UINT8_RELAXED(code[target_i - 1].op.code)];
                if (prev_op != RETURN_VALUE) {
                    return 0;
                }
                if (!binop_range_safe_from_notimplemented(func, fcode, cur, target_i, ni_name_idx)) {
                    return 0;
                }
                *out_start = cur;
                *out_end = target_i;
                return 1;
            }
            cur = target_i;
        }
        else {
            break;
        }
    }
    if (ni_name_idx < 0 && binop_range_safe_from_notimplemented(func, fcode, 0, code_len, -1)) {
        *out_start = 0;
        *out_end = code_len;
        return 1;
    }
    return 0;
}

static int
binop_inline_math_guard_fallback(PyObject *lhs, PyObject *rhs)
{
    (void)lhs;
    (void)rhs;
    return 0;
}

static PyObject *
binop_inline_math_action_fallback(PyObject *lhs, PyObject *rhs)
{
    (void)lhs;
    (void)rhs;
    return NULL;
}

static _PyBinaryOpSpecializationDescr _Py_InlineMathBinOp_Descr = {
    .oparg = 0,
    .lhs_type = NULL,
    .rhs_type = NULL,
    .guard = binop_inline_math_guard_fallback,
    .action = binop_inline_math_action_fallback,
    .result_type = NULL,
    .result_unique = 2,
};

static _PyBinaryOpSpecializationDescr _Py_InlineGetItem_Descr = {
    .oparg = NB_SUBSCR,
    .lhs_type = NULL,
    .rhs_type = NULL,
    .guard = binop_inline_math_guard_fallback,
    .action = binop_inline_math_action_fallback,
    .result_type = NULL,
    .result_unique = 3,
};

static int
binop_lookup_slot_offset(PyTypeObject *tp, PyObject *attr_name, int is_store, uint16_t *out_offset)
{
    if (tp == NULL || attr_name == NULL || !PyUnicode_CheckExact(attr_name)) {
        return 0;
    }
    if (tp->tp_getattro != PyObject_GenericGetAttr) {
        return 0;
    }
    if (is_store && tp->tp_setattro != PyObject_GenericSetAttr) {
        return 0;
    }
    unsigned int dummy_ver = 0;
    PyObject *descr = _PyType_LookupRefAndVersion(tp, attr_name, &dummy_ver);
    if (descr == NULL) {
        return 0;
    }
    if (!Py_IS_TYPE(descr, &PyMemberDescr_Type)) {
        Py_DECREF(descr);
        return 0;
    }
    PyMemberDescrObject *member = (PyMemberDescrObject *)descr;
    struct PyMemberDef *dmem = member->d_member;
    int ok = 0;
    if (PyType_IsSubtype(tp, member->d_common.d_type) &&
        (dmem->type == Py_T_OBJECT_EX || dmem->type == _Py_T_OBJECT) &&
        !(dmem->flags & (_Py_AFTER_ITEMS | Py_AUDIT_READ)) &&
        (!is_store || !(dmem->flags & Py_READONLY)) &&
        dmem->offset > 0 && dmem->offset <= 0xFFF)
    {
        *out_offset = (uint16_t)dmem->offset;
        ok = 1;
    }
    Py_DECREF(descr);
    return ok;
}

static int
spec_lookup_dict_slot_or_offset(PyTypeObject *tp, PyObject *attr_name, int16_t *out_slot_idx)
{
    uint16_t offset = 0;
    if (binop_lookup_slot_offset(tp, attr_name, 0, &offset)) {
        *out_slot_idx = -(int16_t)offset;
        return 1;
    }
    if ((tp->tp_flags & (Py_TPFLAGS_HEAPTYPE | Py_TPFLAGS_INLINE_VALUES)) !=
        (Py_TPFLAGS_HEAPTYPE | Py_TPFLAGS_INLINE_VALUES))
    {
        return 0;
    }
    if (_PyType_Lookup(tp, attr_name) != NULL) {
        return 0;
    }
    PyHeapTypeObject *ht = (PyHeapTypeObject *)tp;
    if (ht->ht_cached_keys == NULL) {
        return 0;
    }
    Py_ssize_t idx = _PyDictKeys_StringLookup(ht->ht_cached_keys, attr_name);
    if (idx < 0 || idx > 32767 || PyObject_Hash(attr_name) == -1) {
        PyErr_Clear();
        return 0;
    }
    *out_slot_idx = (int16_t)idx;
    return 1;
}

static int
getitem_check_single_slot_wrap_type(PyTypeObject *wrap_tp, int16_t *out_wrap_slot_idx)
{
    if (wrap_tp == NULL || !PyType_Check((PyObject *)wrap_tp)) {
        return 0;
    }
    if ((wrap_tp->tp_flags & Py_TPFLAGS_HEAPTYPE) == 0 ||
        wrap_tp->tp_new != PyBaseObject_Type.tp_new ||
        wrap_tp->tp_alloc != PyType_GenericAlloc ||
        wrap_tp->tp_version_tag == 0)
    {
        return 0;
    }
    PyObject *init_fn = _PyType_Lookup(wrap_tp, &_Py_ID(__init__));
    if (init_fn == NULL || !PyFunction_Check(init_fn)) {
        return 0;
    }
    PyCodeObject *ico = (PyCodeObject *)PyFunction_GET_CODE(init_fn);
    if (ico->co_argcount != 2 || function_kind(ico) != SIMPLE_FUNCTION ||
        PyTuple_GET_SIZE(ico->co_names) != 1)
    {
        return 0;
    }
    PyObject *slot_name = PyTuple_GET_ITEM(ico->co_names, 0);
    uint16_t offset = 0;
    if (wrap_tp->tp_dictoffset == 0 &&
        (wrap_tp->tp_flags & Py_TPFLAGS_MANAGED_DICT) == 0 &&
        wrap_tp->tp_basicsize == (Py_ssize_t)(sizeof(PyObject) + sizeof(PyObject *)) &&
        binop_lookup_slot_offset(wrap_tp, slot_name, 1, &offset) &&
        offset == sizeof(PyObject))
    {
        *out_wrap_slot_idx = -(int16_t)offset;
        return 1;
    }
    if ((wrap_tp->tp_flags & Py_TPFLAGS_INLINE_VALUES) != 0) {
        PyHeapTypeObject *wht = (PyHeapTypeObject *)wrap_tp;
        if (wht->ht_cached_keys != NULL && wht->ht_cached_keys->dk_nentries == 1 &&
            _PyDictKeys_StringLookup(wht->ht_cached_keys, slot_name) == 0)
        {
            *out_wrap_slot_idx = 0;
            return 1;
        }
    }
    return 0;
}

static int
getitem_match_wrapped_dict_pattern(PyFunctionObject *func, PyCodeObject *fcode,
                                   PyHeapTypeObject *ht,
                                   int16_t *out_dict_slot, PyObject **out_dict_attr,
                                   PyTypeObject **out_wrap_tp, int16_t *out_wrap_slot)
{
    if (fcode->co_argcount != 2 || function_kind(fcode) != SIMPLE_FUNCTION ||
        !PyDict_CheckExact(func->func_globals))
    {
        return 0;
    }
    _Py_CODEUNIT *code = _PyCode_CODE(fcode);
    int code_len = (int)Py_SIZE(fcode);
    int nnames = (int)PyTuple_GET_SIZE(fcode->co_names);
    int cur = 0;
    uint8_t op = 0;
    int arg = 0;
    cur = binop_next_inst(code, code_len, cur, &op, &arg);
    if (cur < 0 || op != LOAD_GLOBAL || (arg & 1) != 1 || (arg >> 1) >= nnames) {
        return 0;
    }
    PyObject *wrap_name = PyTuple_GET_ITEM(fcode->co_names, arg >> 1);
    cur = binop_next_inst(code, code_len, cur, &op, &arg);
    if (cur < 0 || (op != LOAD_FAST && op != LOAD_FAST_BORROW) || arg != 0) {
        return 0;
    }
    cur = binop_next_inst(code, code_len, cur, &op, &arg);
    if (cur < 0 || op != LOAD_ATTR || (arg & 1) != 0 || (arg >> 1) >= nnames) {
        return 0;
    }
    PyObject *attr_name = PyTuple_GET_ITEM(fcode->co_names, arg >> 1);
    cur = binop_next_inst(code, code_len, cur, &op, &arg);
    if (cur < 0 || (op != LOAD_FAST && op != LOAD_FAST_BORROW) || arg != 1) {
        return 0;
    }
    cur = binop_next_inst(code, code_len, cur, &op, &arg);
    if (cur < 0 || op != BINARY_OP || arg != NB_SUBSCR) {
        return 0;
    }
    cur = binop_next_inst(code, code_len, cur, &op, &arg);
    if (cur < 0 || op != CALL || arg != 1) {
        return 0;
    }
    cur = binop_next_inst(code, code_len, cur, &op, &arg);
    if (cur != code_len || op != RETURN_VALUE) {
        return 0;
    }
    int16_t slot_idx = 0;
    if (!spec_lookup_dict_slot_or_offset(&ht->ht_type, attr_name, &slot_idx)) {
        return 0;
    }
    PyObject *wrap_obj = PyDict_GetItemWithError(func->func_globals, wrap_name);
    int16_t wrap_slot = 0;
    if (wrap_obj == NULL ||
        !getitem_check_single_slot_wrap_type((PyTypeObject *)wrap_obj, &wrap_slot))
    {
        return 0;
    }
    *out_dict_slot = slot_idx;
    *out_dict_attr = attr_name;
    *out_wrap_tp = (PyTypeObject *)wrap_obj;
    *out_wrap_slot = wrap_slot;
    return 1;
}

static inline PyObject *
spec_get_inline_or_managed_attr(PyObject *obj, int16_t slot_idx, PyObject *attr_name)
{
    if (slot_idx < 0) {
        return *(PyObject **)((char *)obj - slot_idx);
    }
    PyDictValues *dv = _PyObject_InlineValues(obj);
    if (FT_ATOMIC_LOAD_UINT8(dv->valid)) {
        return FT_ATOMIC_LOAD_PTR_RELAXED(dv->values[slot_idx]);
    }
    PyDictObject *dict = _PyObject_GetManagedDict(obj);
    if (dict != NULL && PyDict_CheckExact((PyObject *)dict)) {
        Py_hash_t h = ((PyASCIIObject *)attr_name)->hash;
        if (h != -1) {
            return _PyDict_GetItem_KnownHash((PyObject *)dict, attr_name, h);
        }
    }
    return NULL;
}

static inline int
spec_check_getitem_dict(PyObject *lhs, const _PyGetItemInlinePlan *plan)
{
    if (!plan->enabled) {
        return 0;
    }
    if (plan->dict_slot_idx < 0) {
        PyObject *d = *(PyObject **)((char *)lhs - plan->dict_slot_idx);
        return d != NULL && PyDict_CheckExact(d);
    }
    if (plan->prop_attr_name != NULL) {
        PyDictObject *dict = _PyObject_GetManagedDict(lhs);
        if (dict != NULL && PyDict_CheckExact((PyObject *)dict)) {
            Py_hash_t ph = ((PyASCIIObject *)plan->prop_attr_name)->hash;
            if (ph != -1) {
                PyObject *cached_view = _PyDict_GetItem_KnownHash(
                    (PyObject *)dict, plan->prop_attr_name, ph);
                if (cached_view != NULL) {
                    if (Py_TYPE(cached_view) != plan->prop_view_type) {
                        return 0;
                    }
                    PyObject *vd = NULL;
                    if (plan->prop_view_type->tp_flags & Py_TPFLAGS_INLINE_VALUES) {
                        PyDictValues *vdv = _PyObject_InlineValues(cached_view);
                        if (!FT_ATOMIC_LOAD_UINT8(vdv->valid)) {
                            return 0;
                        }
                        vd = FT_ATOMIC_LOAD_PTR_RELAXED(vdv->values[0]);
                    }
                    else {
                        vd = *(PyObject **)((char *)cached_view + sizeof(PyObject));
                    }
                    return vd != NULL && PyDict_CheckExact(vd);
                }
            }
        }
    }
    PyObject *d = spec_get_inline_or_managed_attr(
        lhs, plan->dict_slot_idx, plan->dict_attr_name);
    return d != NULL && PyDict_CheckExact(d);
}

static int
compile_getitem_inline_plan(PyHeapTypeObject *ht, PyFunctionObject *func,
                            PyCodeObject *fcode, PyObject *lhs)
{
    PyTypeObject *tp = &ht->ht_type;
    if ((tp->tp_flags & Py_TPFLAGS_HEAPTYPE) == 0 ||
        tp->tp_version_tag == 0 ||
        tp->tp_getattro != PyObject_GenericGetAttr)
    {
        return 0;
    }
    if (ht->_spec_cache.getitem_plan.enabled) {
        return _Py_graph_opt_enabled && spec_check_getitem_dict(lhs, &ht->_spec_cache.getitem_plan);
    }

    _PyGetItemInlinePlan plan;
    memset(&plan, 0, sizeof(plan));

    /* Pattern B: `return AtlasView(self._atlas[name])` */
    int16_t dict_slot = 0;
    PyObject *dict_attr = NULL;
    PyTypeObject *wrap_tp = NULL;
    int16_t wrap_slot = 0;
    if (getitem_match_wrapped_dict_pattern(func, fcode, ht, &dict_slot, &dict_attr, &wrap_tp, &wrap_slot)) {
        if (dict_slot >= 0 && PyObject_Hash(dict_attr) == -1) {
            PyErr_Clear();
            return 0;
        }
        plan.enabled = 1;
        plan.dict_slot_idx = dict_slot;
        plan.dict_attr_name = dict_attr;
        plan.wrap_type = wrap_tp;
        plan.wrap_type_version = wrap_tp->tp_version_tag;
        plan.wrap_slot_idx = wrap_slot;
        ht->_spec_cache.getitem_plan = plan;
        return _Py_graph_opt_enabled && spec_check_getitem_dict(lhs, &ht->_spec_cache.getitem_plan);
    }

    /* Pattern A: `return self.<attr>[key]` */
    _Py_CODEUNIT *code = _PyCode_CODE(fcode);
    int code_len = (int)Py_SIZE(fcode);
    int nnames = (int)PyTuple_GET_SIZE(fcode->co_names);
    int cur = 0;
    uint8_t op = 0;
    int arg = 0;
    cur = binop_next_inst(code, code_len, cur, &op, &arg);
    if (cur < 0 || (op != LOAD_FAST && op != LOAD_FAST_BORROW) || arg != 0) {
        return 0;
    }
    cur = binop_next_inst(code, code_len, cur, &op, &arg);
    if (cur < 0 || op != LOAD_ATTR || (arg & 1) != 0 || (arg >> 1) >= nnames) {
        return 0;
    }
    PyObject *attr_name = PyTuple_GET_ITEM(fcode->co_names, arg >> 1);
    cur = binop_next_inst(code, code_len, cur, &op, &arg);
    if (cur < 0 || (op != LOAD_FAST && op != LOAD_FAST_BORROW) || arg != 1) {
        return 0;
    }
    cur = binop_next_inst(code, code_len, cur, &op, &arg);
    if (cur < 0 || op != BINARY_OP || arg != NB_SUBSCR) {
        return 0;
    }
    cur = binop_next_inst(code, code_len, cur, &op, &arg);
    if (cur != code_len || op != RETURN_VALUE) {
        return 0;
    }

    /* Subcase A1: direct `__slots__` or inline-values dict attribute (`return self._atlas[key]`) */
    if (spec_lookup_dict_slot_or_offset(tp, attr_name, &dict_slot)) {
        plan.enabled = 1;
        plan.dict_slot_idx = dict_slot;
        plan.dict_attr_name = attr_name;
        ht->_spec_cache.getitem_plan = plan;
        return _Py_graph_opt_enabled && spec_check_getitem_dict(lhs, &ht->_spec_cache.getitem_plan);
    }

    PyObject *class_descr = _PyType_Lookup(tp, attr_name);
    if (class_descr == NULL) {
        return 0;
    }

    /* Subcase A2: `@cached_property` view (`return self.adj[n]` -> `AdjacencyView(self._adj)[n]`) */
    if ((Py_TYPE(class_descr)->tp_flags & Py_TPFLAGS_MANAGED_DICT) == 0) {
        return 0;
    }
    PyDictObject *cp_dict = _PyObject_GetManagedDict(class_descr);
    PyObject *prop_fn_o = NULL;
    if (cp_dict != NULL && PyDict_CheckExact((PyObject *)cp_dict)) {
        prop_fn_o = PyDict_GetItemString((PyObject *)cp_dict, "func");
    }
    else if (Py_TYPE(class_descr)->tp_flags & Py_TPFLAGS_INLINE_VALUES) {
        PyHeapTypeObject *cp_ht = (PyHeapTypeObject *)Py_TYPE(class_descr);
        if (cp_ht->ht_cached_keys != NULL) {
            Py_ssize_t f_idx = _PyDictKeys_StringLookup(cp_ht->ht_cached_keys, &_Py_ID(func));
            if (f_idx >= 0 && FT_ATOMIC_LOAD_UINT8(_PyObject_InlineValues(class_descr)->valid)) {
                prop_fn_o = _PyObject_InlineValues(class_descr)->values[f_idx];
            }
        }
    }
    if (prop_fn_o == NULL || !PyFunction_Check(prop_fn_o)) {
        return 0;
    }
    PyFunctionObject *prop_fn = (PyFunctionObject *)prop_fn_o;
    PyCodeObject *pcode = (PyCodeObject *)prop_fn->func_code;
    if (pcode->co_argcount != 1 || function_kind(pcode) != SIMPLE_FUNCTION ||
        !PyDict_CheckExact(prop_fn->func_globals))
    {
        return 0;
    }
    _Py_CODEUNIT *p_inst = _PyCode_CODE(pcode);
    int p_len = (int)Py_SIZE(pcode);
    int p_nnames = (int)PyTuple_GET_SIZE(pcode->co_names);
    int p_cur = 0;
    p_cur = binop_next_inst(p_inst, p_len, p_cur, &op, &arg);
    if (p_cur < 0 || op != LOAD_GLOBAL || (arg & 1) != 1 || (arg >> 1) >= p_nnames) {
        return 0;
    }
    PyObject *view_type_name = PyTuple_GET_ITEM(pcode->co_names, arg >> 1);
    p_cur = binop_next_inst(p_inst, p_len, p_cur, &op, &arg);
    if (p_cur < 0 || (op != LOAD_FAST && op != LOAD_FAST_BORROW) || arg != 0) {
        return 0;
    }
    p_cur = binop_next_inst(p_inst, p_len, p_cur, &op, &arg);
    if (p_cur < 0 || op != LOAD_ATTR || (arg & 1) != 0 || (arg >> 1) >= p_nnames) {
        return 0;
    }
    PyObject *inner_attr = PyTuple_GET_ITEM(pcode->co_names, arg >> 1);
    p_cur = binop_next_inst(p_inst, p_len, p_cur, &op, &arg);
    if (p_cur < 0 || op != CALL || arg != 1) {
        return 0;
    }
    p_cur = binop_next_inst(p_inst, p_len, p_cur, &op, &arg);
    if (p_cur != p_len || op != RETURN_VALUE) {
        return 0;
    }
    int16_t inner_slot = 0;
    if (!spec_lookup_dict_slot_or_offset(tp, inner_attr, &inner_slot)) {
        return 0;
    }
    PyObject *view_tp_obj = PyDict_GetItemWithError(prop_fn->func_globals, view_type_name);
    int16_t view_wrap_slot = 0;
    if (view_tp_obj == NULL ||
        !getitem_check_single_slot_wrap_type((PyTypeObject *)view_tp_obj, &view_wrap_slot))
    {
        return 0;
    }
    PyTypeObject *view_tp = (PyTypeObject *)view_tp_obj;
    PyObject *view_gi = _PyType_Lookup(view_tp, &_Py_ID(__getitem__));
    if (view_gi == NULL || !PyFunction_Check(view_gi) ||
        ((PyFunctionObject *)view_gi)->func_version == 0)
    {
        return 0;
    }
    int16_t view_dict_slot = 0;
    PyObject *view_dict_attr = NULL;
    if (!getitem_match_wrapped_dict_pattern(
            (PyFunctionObject *)view_gi,
            (PyCodeObject *)PyFunction_GET_CODE(view_gi),
            (PyHeapTypeObject *)view_tp,
            &view_dict_slot, &view_dict_attr, &wrap_tp, &wrap_slot) ||
        view_dict_slot != view_wrap_slot)
    {
        return 0;
    }
    if ((inner_slot >= 0 && PyObject_Hash(inner_attr) == -1) ||
        PyObject_Hash(attr_name) == -1)
    {
        PyErr_Clear();
        return 0;
    }
    plan.enabled = 1;
    plan.dict_slot_idx = inner_slot;
    plan.dict_attr_name = inner_attr;
    plan.wrap_type = wrap_tp;
    plan.wrap_type_version = wrap_tp->tp_version_tag;
    plan.wrap_slot_idx = wrap_slot;
    plan.prop_attr_name = attr_name;
    plan.prop_view_type = view_tp;
    plan.prop_view_type_version = view_tp->tp_version_tag;
    plan.prop_view_getitem = view_gi;
    plan.prop_view_getitem_version = ((PyFunctionObject *)view_gi)->func_version;
    ht->_spec_cache.getitem_plan = plan;
    return _Py_graph_opt_enabled && spec_check_getitem_dict(lhs, &ht->_spec_cache.getitem_plan);
}

PyObject *
_PyType_TryFastInlineIterDict(PyObject *self)
{
    if (__builtin_expect(!_Py_graph_opt_enabled, 0)) {
        return NULL;
    }
    PyTypeObject *tp = Py_TYPE(self);
    if ((tp->tp_flags & Py_TPFLAGS_HEAPTYPE) == 0 ||
        tp->tp_version_tag == 0 ||
        tp->tp_getattro != PyObject_GenericGetAttr)
    {
        return NULL;
    }
    PyHeapTypeObject *ht = (PyHeapTypeObject *)tp;
    uint8_t state = FT_ATOMIC_LOAD_UINT8_RELAXED(ht->_spec_cache.iter_enabled);
    if (state == 2 && ht->_spec_cache.iter_type_version == tp->tp_version_tag) {
        return NULL;
    }
    if (state != 1 ||
        ht->_spec_cache.iter_type_version != tp->tp_version_tag ||
        ht->_spec_cache.iter_func == NULL ||
        ((PyFunctionObject *)ht->_spec_cache.iter_func)->func_version !=
            ht->_spec_cache.iter_func_version)
    {
        ht->_spec_cache.iter_type_version = tp->tp_version_tag;
        FT_ATOMIC_STORE_UINT8_RELAXED(ht->_spec_cache.iter_enabled, 2);
        PyObject *descr = _PyType_Lookup(tp, &_Py_ID(__iter__));
        if (descr == NULL || !PyFunction_Check(descr)) {
            return NULL;
        }
        PyFunctionObject *fn = (PyFunctionObject *)descr;
        if (fn->func_version == 0 || !PyDict_CheckExact(fn->func_builtins)) {
            return NULL;
        }
        PyCodeObject *fcode = (PyCodeObject *)fn->func_code;
        if (fcode->co_argcount != 1 || function_kind(fcode) != SIMPLE_FUNCTION) {
            return NULL;
        }
        _Py_CODEUNIT *code = _PyCode_CODE(fcode);
        int code_len = (int)Py_SIZE(fcode);
        int nnames = (int)PyTuple_GET_SIZE(fcode->co_names);
        int cur = 0;
        uint8_t op = 0;
        int arg = 0;
        cur = binop_next_inst(code, code_len, cur, &op, &arg);
        if (cur < 0 || op != LOAD_GLOBAL || (arg & 1) != 1 || (arg >> 1) >= nnames) {
            return NULL;
        }
        PyObject *gname = PyTuple_GET_ITEM(fcode->co_names, arg >> 1);
        if (!_PyUnicode_EqualToASCIIString(gname, "iter")) {
            return NULL;
        }
        if (PyDict_CheckExact(fn->func_globals) &&
            PyDict_GetItemWithError(fn->func_globals, gname) != NULL)
        {
            return NULL;
        }
        cur = binop_next_inst(code, code_len, cur, &op, &arg);
        if (cur < 0 || (op != LOAD_FAST && op != LOAD_FAST_BORROW) || arg != 0) {
            return NULL;
        }
        cur = binop_next_inst(code, code_len, cur, &op, &arg);
        if (cur < 0 || op != LOAD_ATTR || (arg & 1) != 0 || (arg >> 1) >= nnames) {
            return NULL;
        }
        PyObject *attr_name = PyTuple_GET_ITEM(fcode->co_names, arg >> 1);
        cur = binop_next_inst(code, code_len, cur, &op, &arg);
        if (cur < 0 || op != CALL || arg != 1) {
            return NULL;
        }
        cur = binop_next_inst(code, code_len, cur, &op, &arg);
        if (cur != code_len || op != RETURN_VALUE) {
            return NULL;
        }
        int16_t slot_idx = 0;
        if (!spec_lookup_dict_slot_or_offset(tp, attr_name, &slot_idx)) {
            return NULL;
        }
        ht->_spec_cache.iter_slot_idx = slot_idx;
        ht->_spec_cache.iter_attr_name = attr_name;
        ht->_spec_cache.iter_func = descr;
        ht->_spec_cache.iter_func_version = fn->func_version;
        ht->_spec_cache.iter_type_version = tp->tp_version_tag;
        FT_ATOMIC_STORE_UINT8_RELAXED(ht->_spec_cache.iter_enabled, 1);
    }
    PyObject *d = spec_get_inline_or_managed_attr(
        self, ht->_spec_cache.iter_slot_idx, ht->_spec_cache.iter_attr_name);
    if (d != NULL && PyDict_CheckExact(d)) {
        return d;
    }
    return NULL;
}

static void
classify_std_binop_plan(_PyBinOpInlinePlan *plan)
{
    plan->std_kind = _Py_PLAN_STD_NONE;
    if (plan->is_inplace) {
        return;
    }
    if (plan->n_slots == 3 && plan->rpn_len == 9) {
        uint16_t o0 = plan->init_offsets[0];
        uint16_t o1 = plan->init_offsets[1];
        uint16_t o2 = plan->init_offsets[2];
        if (plan->rhs_mode == 0 &&
            plan->rpn_op[0] == _Py_RPN_SELF_SLOT  && plan->rpn_arg[0] == o0 &&
            plan->rpn_op[1] == _Py_RPN_OTHER_SLOT && plan->rpn_arg[1] == o0 &&
            plan->rpn_op[3] == _Py_RPN_SELF_SLOT  && plan->rpn_arg[3] == o1 &&
            plan->rpn_op[4] == _Py_RPN_OTHER_SLOT && plan->rpn_arg[4] == o1 &&
            plan->rpn_op[6] == _Py_RPN_SELF_SLOT  && plan->rpn_arg[6] == o2 &&
            plan->rpn_op[7] == _Py_RPN_OTHER_SLOT && plan->rpn_arg[7] == o2 &&
            plan->rpn_op[2] == plan->rpn_op[5] && plan->rpn_op[5] == plan->rpn_op[8])
        {
            if (plan->rpn_op[2] == _Py_RPN_ADD) {
                plan->std_kind = _Py_PLAN_STD_VEC3_ADD;
            }
            else if (plan->rpn_op[2] == _Py_RPN_SUB) {
                plan->std_kind = _Py_PLAN_STD_VEC3_SUB;
            }
        }
        else if (plan->rhs_mode == 1 &&
                 plan->rpn_op[0] == _Py_RPN_SELF_SLOT && plan->rpn_arg[0] == o0 &&
                 plan->rpn_op[1] == _Py_RPN_OTHER_SCALAR &&
                 plan->rpn_op[2] == _Py_RPN_MUL &&
                 plan->rpn_op[3] == _Py_RPN_SELF_SLOT && plan->rpn_arg[3] == o1 &&
                 plan->rpn_op[4] == _Py_RPN_OTHER_SCALAR &&
                 plan->rpn_op[5] == _Py_RPN_MUL &&
                 plan->rpn_op[6] == _Py_RPN_SELF_SLOT && plan->rpn_arg[6] == o2 &&
                 plan->rpn_op[7] == _Py_RPN_OTHER_SCALAR &&
                 plan->rpn_op[8] == _Py_RPN_MUL)
        {
            plan->std_kind = _Py_PLAN_STD_VEC3_MUL_SCALAR;
        }
    }
    else if (plan->n_slots == 2 && plan->rhs_mode == 0) {
        uint16_t o0 = plan->init_offsets[0];
        uint16_t o1 = plan->init_offsets[1];
        if (plan->rpn_len == 6 &&
            plan->rpn_op[0] == _Py_RPN_SELF_SLOT  && plan->rpn_arg[0] == o0 &&
            plan->rpn_op[1] == _Py_RPN_OTHER_SLOT && plan->rpn_arg[1] == o0 &&
            plan->rpn_op[3] == _Py_RPN_SELF_SLOT  && plan->rpn_arg[3] == o1 &&
            plan->rpn_op[4] == _Py_RPN_OTHER_SLOT && plan->rpn_arg[4] == o1 &&
            plan->rpn_op[2] == plan->rpn_op[5])
        {
            if (plan->rpn_op[2] == _Py_RPN_ADD) {
                plan->std_kind = _Py_PLAN_STD_DUAL_ADD;
            }
            else if (plan->rpn_op[2] == _Py_RPN_SUB) {
                plan->std_kind = _Py_PLAN_STD_DUAL_SUB;
            }
        }
        else if (plan->rpn_len == 10 &&
                 plan->rpn_op[0] == _Py_RPN_SELF_SLOT  && plan->rpn_arg[0] == o0 &&
                 plan->rpn_op[1] == _Py_RPN_OTHER_SLOT && plan->rpn_arg[1] == o0 &&
                 plan->rpn_op[2] == _Py_RPN_MUL &&
                 plan->rpn_op[3] == _Py_RPN_SELF_SLOT  && plan->rpn_arg[3] == o0 &&
                 plan->rpn_op[4] == _Py_RPN_OTHER_SLOT && plan->rpn_arg[4] == o1 &&
                 plan->rpn_op[5] == _Py_RPN_MUL &&
                 plan->rpn_op[6] == _Py_RPN_SELF_SLOT  && plan->rpn_arg[6] == o1 &&
                 plan->rpn_op[7] == _Py_RPN_OTHER_SLOT && plan->rpn_arg[7] == o0 &&
                 plan->rpn_op[8] == _Py_RPN_MUL &&
                 plan->rpn_op[9] == _Py_RPN_ADD)
        {
            plan->std_kind = _Py_PLAN_STD_DUAL_MUL_SAME;
        }
    }
    else if (plan->n_slots == 4 && plan->rpn_len == 28 && plan->rhs_mode == 0) {
        uint16_t a = plan->init_offsets[0];
        uint16_t b = plan->init_offsets[1];
        uint16_t c = plan->init_offsets[2];
        uint16_t d = plan->init_offsets[3];
        if (plan->rpn_op[0]  == _Py_RPN_SELF_SLOT  && plan->rpn_arg[0]  == a &&
            plan->rpn_op[1]  == _Py_RPN_OTHER_SLOT && plan->rpn_arg[1]  == a &&
            plan->rpn_op[2]  == _Py_RPN_MUL &&
            plan->rpn_op[3]  == _Py_RPN_SELF_SLOT  && plan->rpn_arg[3]  == b &&
            plan->rpn_op[4]  == _Py_RPN_OTHER_SLOT && plan->rpn_arg[4]  == c &&
            plan->rpn_op[5]  == _Py_RPN_MUL &&
            plan->rpn_op[6]  == _Py_RPN_ADD &&
            plan->rpn_op[7]  == _Py_RPN_SELF_SLOT  && plan->rpn_arg[7]  == a &&
            plan->rpn_op[8]  == _Py_RPN_OTHER_SLOT && plan->rpn_arg[8]  == b &&
            plan->rpn_op[9]  == _Py_RPN_MUL &&
            plan->rpn_op[10] == _Py_RPN_SELF_SLOT  && plan->rpn_arg[10] == b &&
            plan->rpn_op[11] == _Py_RPN_OTHER_SLOT && plan->rpn_arg[11] == d &&
            plan->rpn_op[12] == _Py_RPN_MUL &&
            plan->rpn_op[13] == _Py_RPN_ADD &&
            plan->rpn_op[14] == _Py_RPN_SELF_SLOT  && plan->rpn_arg[14] == c &&
            plan->rpn_op[15] == _Py_RPN_OTHER_SLOT && plan->rpn_arg[15] == a &&
            plan->rpn_op[16] == _Py_RPN_MUL &&
            plan->rpn_op[17] == _Py_RPN_SELF_SLOT  && plan->rpn_arg[17] == d &&
            plan->rpn_op[18] == _Py_RPN_OTHER_SLOT && plan->rpn_arg[18] == c &&
            plan->rpn_op[19] == _Py_RPN_MUL &&
            plan->rpn_op[20] == _Py_RPN_ADD &&
            plan->rpn_op[21] == _Py_RPN_SELF_SLOT  && plan->rpn_arg[21] == c &&
            plan->rpn_op[22] == _Py_RPN_OTHER_SLOT && plan->rpn_arg[22] == b &&
            plan->rpn_op[23] == _Py_RPN_MUL &&
            plan->rpn_op[24] == _Py_RPN_SELF_SLOT  && plan->rpn_arg[24] == d &&
            plan->rpn_op[25] == _Py_RPN_OTHER_SLOT && plan->rpn_arg[25] == d &&
            plan->rpn_op[26] == _Py_RPN_MUL &&
            plan->rpn_op[27] == _Py_RPN_ADD)
        {
            plan->std_kind = _Py_PLAN_STD_MAT2_MATMUL;
        }
    }
}

static int
compile_binop_inline_plan(PyHeapTypeObject *ht, PyFunctionObject *func, PyCodeObject *fcode,
                          PyObject *lhs, PyObject *rhs, int oparg,
                          int branch_start, int branch_end)
{
    PyTypeObject *lhs_tp = (PyTypeObject *)ht;
    PyTypeObject *rhs_tp = Py_TYPE(rhs);
    if (Py_TYPE(lhs_tp) != &PyType_Type ||
        lhs_tp->tp_new != PyBaseObject_Type.tp_new ||
        lhs_tp->tp_alloc != PyType_GenericAlloc ||
        lhs_tp->tp_dictoffset != 0 ||
        lhs_tp->tp_finalize != NULL ||
        lhs_tp->tp_del != NULL)
    {
        return 0;
    }
    uint8_t rhs_mode;
    if (rhs_tp == lhs_tp) {
        rhs_mode = 0;
    }
    else if (rhs_tp == &PyFloat_Type || rhs_tp == &PyLong_Type) {
        rhs_mode = 1;
    }
    else {
        return 0;
    }
    int plan_slot = _Py_BinOpPlanSlotIndex(oparg, rhs_mode);
    if (plan_slot < 0) {
        return 0;
    }
    if (PyBytes_GET_SIZE(fcode->co_exceptiontable) != 0) {
        return 0;
    }

    _PyBinOpInlinePlan tmp_plan;
    memset(&tmp_plan, 0, sizeof(tmp_plan));
    tmp_plan.rhs_mode = rhs_mode;
    int n_consts = 0;

    const _Py_CODEUNIT *code = _PyCode_CODE(fcode);
    Py_ssize_t nnames = PyTuple_GET_SIZE(fcode->co_names);
    Py_ssize_t nconsts = PyTuple_GET_SIZE(fcode->co_consts);

    uint8_t op = 0;
    int arg = 0;
    int cur = binop_next_inst(code, branch_end, branch_start, &op, &arg);
    if (cur < 0) {
        return 0;
    }

    /* Case A: Constructive dunder `return Cls(e0, ..., ek-1)` */
    if (op == LOAD_GLOBAL && (arg & 1) == 1) {
        int cls_name_idx = arg >> 1;
        if (cls_name_idx < 0 || cls_name_idx >= nnames) {
            return 0;
        }
        PyObject *cls_obj = binop_lookup_global(
            func, PyTuple_GET_ITEM(fcode->co_names, cls_name_idx));
        if (cls_obj != (PyObject *)lhs_tp) {
            return 0;
        }

        unsigned int init_tp_ver = 0;
        PyObject *init_obj = get_init_for_simple_managed_python_class(lhs_tp, &init_tp_ver);
        if (init_obj == NULL || !init_tp_ver) {
            Py_XDECREF(init_obj);
            return 0;
        }
        PyCodeObject *init_co = (PyCodeObject *)PyFunction_GET_CODE(init_obj);
        int n_slots = init_co->co_argcount - 1;
        if (n_slots < 1 || n_slots > _Py_BINOP_MAX_SLOTS ||
            Py_SIZE(init_co) < 4 + n_slots * 6)
        {
            Py_DECREF(init_obj);
            return 0;
        }
        const _Py_CODEUNIT *ic = _PyCode_CODE(init_co);
        Py_ssize_t init_nnames = PyTuple_GET_SIZE(init_co->co_names);
        for (int k = 0; k < n_slots; k++) {
            uint8_t lop = _PyOpcode_Deopt[FT_ATOMIC_LOAD_UINT8_RELAXED(ic[2 + k * 6].op.code)];
            int larg = ic[2 + k * 6].op.arg;
            uint8_t sop = _PyOpcode_Deopt[FT_ATOMIC_LOAD_UINT8_RELAXED(ic[3 + k * 6].op.code)];
            int sarg = ic[3 + k * 6].op.arg;
            if ((lop != LOAD_FAST_BORROW_LOAD_FAST_BORROW && lop != LOAD_FAST_LOAD_FAST) ||
                larg != (((k + 1) << 4) | 0) ||
                sop != STORE_ATTR || sarg < 0 || sarg >= init_nnames)
            {
                Py_DECREF(init_obj);
                return 0;
            }
            if (!binop_lookup_slot_offset(lhs_tp, PyTuple_GET_ITEM(init_co->co_names, sarg),
                                          1, &tmp_plan.init_offsets[k]))
            {
                Py_DECREF(init_obj);
                return 0;
            }
            PyObject *cur_val = *(PyObject **)((char *)lhs + tmp_plan.init_offsets[k]);
            if (cur_val == NULL || !PyFloat_CheckExact(cur_val)) {
                Py_DECREF(init_obj);
                return 0;
            }
            if (rhs_mode == 0) {
                PyObject *rhs_val = *(PyObject **)((char *)rhs + tmp_plan.init_offsets[k]);
                if (rhs_val == NULL || !PyFloat_CheckExact(rhs_val)) {
                    Py_DECREF(init_obj);
                    return 0;
                }
            }
        }
        uint8_t rc_op = _PyOpcode_Deopt[FT_ATOMIC_LOAD_UINT8_RELAXED(ic[2 + n_slots * 6].op.code)];
        int rc_arg = ic[2 + n_slots * 6].op.arg;
        uint8_t ret_op = _PyOpcode_Deopt[FT_ATOMIC_LOAD_UINT8_RELAXED(ic[3 + n_slots * 6].op.code)];
        Py_DECREF(init_obj);
        if (ret_op != RETURN_VALUE ||
            !((rc_op == LOAD_COMMON_CONSTANT && rc_arg == CONSTANT_NONE) ||
              (rc_op == LOAD_CONST &&
               PyTuple_GET_ITEM(init_co->co_consts, rc_arg) == Py_None)))
        {
            return 0;
        }
        tmp_plan.n_slots = (uint8_t)n_slots;
        tmp_plan.is_inplace = 0;

        int stack_depth = 0;
        int rpn_len = 0;
        while (cur >= 0 && cur < branch_end) {
            cur = binop_next_inst(code, branch_end, cur, &op, &arg);
            if (cur < 0) {
                return 0;
            }
            if (op == CALL) {
                if (arg != n_slots || stack_depth != n_slots) {
                    return 0;
                }
                cur = binop_next_inst(code, branch_end, cur, &op, &arg);
                if (cur != branch_end || op != RETURN_VALUE) {
                    return 0;
                }
                tmp_plan.rpn_len = (uint8_t)rpn_len;
                tmp_plan.enabled = 1;
                classify_std_binop_plan(&tmp_plan);
                ht->_spec_cache.inline_plans[plan_slot] = tmp_plan;
                return 1;
            }
            if (rpn_len >= _Py_BINOP_MAX_RPN) {
                return 0;
            }
            if ((op == LOAD_FAST || op == LOAD_FAST_BORROW) && arg == 0) {
                uint8_t aop = 0;
                int aarg = 0;
                cur = binop_next_inst(code, branch_end, cur, &aop, &aarg);
                if (cur < 0 || aop != LOAD_ATTR || (aarg & 1) != 0 ||
                    (aarg >> 1) < 0 || (aarg >> 1) >= nnames)
                {
                    return 0;
                }
                uint16_t off = 0;
                if (!binop_lookup_slot_offset(lhs_tp, PyTuple_GET_ITEM(fcode->co_names, aarg >> 1),
                                              0, &off))
                {
                    return 0;
                }
                tmp_plan.rpn_op[rpn_len] = _Py_RPN_SELF_SLOT;
                tmp_plan.rpn_arg[rpn_len] = off;
                rpn_len++;
                stack_depth++;
            }
            else if ((op == LOAD_FAST || op == LOAD_FAST_BORROW) && arg == 1) {
                if (rhs_mode == 0) {
                    uint8_t aop = 0;
                    int aarg = 0;
                    cur = binop_next_inst(code, branch_end, cur, &aop, &aarg);
                    if (cur < 0 || aop != LOAD_ATTR || (aarg & 1) != 0 ||
                        (aarg >> 1) < 0 || (aarg >> 1) >= nnames)
                    {
                        return 0;
                    }
                    uint16_t off = 0;
                    if (!binop_lookup_slot_offset(lhs_tp, PyTuple_GET_ITEM(fcode->co_names, aarg >> 1),
                                                  0, &off))
                    {
                        return 0;
                    }
                    tmp_plan.rpn_op[rpn_len] = _Py_RPN_OTHER_SLOT;
                    tmp_plan.rpn_arg[rpn_len] = off;
                    rpn_len++;
                    stack_depth++;
                }
                else {
                    tmp_plan.rpn_op[rpn_len] = _Py_RPN_OTHER_SCALAR;
                    tmp_plan.rpn_arg[rpn_len] = 0;
                    rpn_len++;
                    stack_depth++;
                }
            }
            else if (op == LOAD_CONST || op == LOAD_SMALL_INT) {
                double cval = 0.0;
                if (op == LOAD_SMALL_INT) {
                    cval = (double)arg;
                }
                else {
                    if (arg < 0 || arg >= nconsts) {
                        return 0;
                    }
                    PyObject *co = PyTuple_GET_ITEM(fcode->co_consts, arg);
                    if (PyFloat_CheckExact(co)) {
                        cval = PyFloat_AS_DOUBLE(co);
                    }
                    else if (_PyLong_CheckExactAndCompact(co)) {
                        cval = (double)_PyLong_CompactValue((PyLongObject *)co);
                    }
                    else {
                        return 0;
                    }
                }
                int cidx = -1;
                for (int c = 0; c < n_consts; c++) {
                    if (tmp_plan.consts[c] == cval) {
                        cidx = c;
                        break;
                    }
                }
                if (cidx < 0) {
                    if (n_consts >= 2) {
                        return 0;
                    }
                    cidx = n_consts++;
                    tmp_plan.consts[cidx] = cval;
                }
                tmp_plan.rpn_op[rpn_len] = (uint8_t)(_Py_RPN_CONST0 + cidx);
                tmp_plan.rpn_arg[rpn_len] = 0;
                rpn_len++;
                stack_depth++;
            }
            else if (op == UNARY_NEGATIVE) {
                if (stack_depth < 1) {
                    return 0;
                }
                tmp_plan.rpn_op[rpn_len] = _Py_RPN_NEG;
                tmp_plan.rpn_arg[rpn_len] = 0;
                rpn_len++;
            }
            else if (op == BINARY_OP) {
                if (stack_depth < 2) {
                    return 0;
                }
                uint8_t rop = 0;
                if (arg == NB_ADD) {
                    rop = _Py_RPN_ADD;
                }
                else if (arg == NB_SUBTRACT) {
                    rop = _Py_RPN_SUB;
                }
                else if (arg == NB_MULTIPLY) {
                    rop = _Py_RPN_MUL;
                }
                else if (arg == NB_TRUE_DIVIDE) {
                    rop = _Py_RPN_DIV;
                }
                else if (arg == NB_POWER) {
                    rop = _Py_RPN_POW;
                }
                else {
                    return 0;
                }
                tmp_plan.rpn_op[rpn_len] = rop;
                tmp_plan.rpn_arg[rpn_len] = 0;
                rpn_len++;
                stack_depth--;
            }
            else {
                return 0;
            }
            if (stack_depth > 8) {
                return 0;
            }
        }
        return 0;
    }

    /* Case B: In-place dunder (`self.x += ...; return self`) */
    if ((op == LOAD_FAST || op == LOAD_FAST_BORROW) && arg == 0) {
        int n_slots = 0;
        int rpn_len = 0;
        while (n_slots < _Py_BINOP_MAX_SLOTS) {
            uint8_t op2 = 0;
            int arg2 = 0;
            cur = binop_next_inst(code, branch_end, cur, &op2, &arg2);
            if (cur < 0) {
                return 0;
            }
            if (op2 == RETURN_VALUE && cur == branch_end && n_slots >= 1) {
                tmp_plan.is_inplace = 1;
                tmp_plan.n_slots = (uint8_t)n_slots;
                tmp_plan.rpn_len = (uint8_t)rpn_len;
                tmp_plan.enabled = 1;
                tmp_plan.std_kind = _Py_PLAN_STD_NONE;
                ht->_spec_cache.inline_plans[plan_slot] = tmp_plan;
                return 1;
            }
            if (op2 != COPY || arg2 != 1) {
                return 0;
            }
            cur = binop_next_inst(code, branch_end, cur, &op2, &arg2);
            if (cur < 0 || op2 != LOAD_ATTR || (arg2 & 1) != 0 ||
                (arg2 >> 1) < 0 || (arg2 >> 1) >= nnames)
            {
                return 0;
            }
            uint16_t lhs_off = 0;
            if (!binop_lookup_slot_offset(lhs_tp, PyTuple_GET_ITEM(fcode->co_names, arg2 >> 1),
                                          1, &lhs_off))
            {
                return 0;
            }
            PyObject *cur_val = *(PyObject **)((char *)lhs + lhs_off);
            if (cur_val == NULL || !PyFloat_CheckExact(cur_val)) {
                return 0;
            }
            cur = binop_next_inst(code, branch_end, cur, &op2, &arg2);
            if (cur < 0 || (op2 != LOAD_FAST && op2 != LOAD_FAST_BORROW) || arg2 != 1) {
                return 0;
            }
            uint16_t rhs_off = 0;
            if (rhs_mode == 0) {
                cur = binop_next_inst(code, branch_end, cur, &op2, &arg2);
                if (cur < 0 || op2 != LOAD_ATTR || (arg2 & 1) != 0 ||
                    (arg2 >> 1) < 0 || (arg2 >> 1) >= nnames)
                {
                    return 0;
                }
                if (!binop_lookup_slot_offset(lhs_tp, PyTuple_GET_ITEM(fcode->co_names, arg2 >> 1),
                                              0, &rhs_off))
                {
                    return 0;
                }
                PyObject *rhs_val = *(PyObject **)((char *)rhs + rhs_off);
                if (rhs_val == NULL || !PyFloat_CheckExact(rhs_val)) {
                    return 0;
                }
            }
            cur = binop_next_inst(code, branch_end, cur, &op2, &arg2);
            if (cur < 0 || op2 != BINARY_OP) {
                return 0;
            }
            uint8_t rop = 0;
            if (arg2 == NB_INPLACE_ADD || arg2 == NB_ADD) {
                rop = _Py_RPN_ADD;
            }
            else if (arg2 == NB_INPLACE_SUBTRACT || arg2 == NB_SUBTRACT) {
                rop = _Py_RPN_SUB;
            }
            else if (arg2 == NB_INPLACE_MULTIPLY || arg2 == NB_MULTIPLY) {
                rop = _Py_RPN_MUL;
            }
            else if (arg2 == NB_INPLACE_TRUE_DIVIDE || arg2 == NB_TRUE_DIVIDE) {
                rop = _Py_RPN_DIV;
            }
            else if (arg2 == NB_INPLACE_POWER || arg2 == NB_POWER) {
                rop = _Py_RPN_POW;
            }
            else {
                return 0;
            }
            cur = binop_next_inst(code, branch_end, cur, &op2, &arg2);
            if (cur < 0 || op2 != SWAP || arg2 != 2) {
                return 0;
            }
            cur = binop_next_inst(code, branch_end, cur, &op2, &arg2);
            if (cur < 0 || op2 != STORE_ATTR || arg2 < 0 || arg2 >= nnames) {
                return 0;
            }
            uint16_t store_off = 0;
            if (!binop_lookup_slot_offset(lhs_tp, PyTuple_GET_ITEM(fcode->co_names, arg2),
                                          1, &store_off) ||
                store_off != lhs_off)
            {
                return 0;
            }
            if (rpn_len + 3 > _Py_BINOP_MAX_RPN) {
                return 0;
            }
            tmp_plan.init_offsets[n_slots++] = lhs_off;
            tmp_plan.rpn_op[rpn_len] = _Py_RPN_SELF_SLOT;
            tmp_plan.rpn_arg[rpn_len] = lhs_off;
            rpn_len++;
            if (rhs_mode == 0) {
                tmp_plan.rpn_op[rpn_len] = _Py_RPN_OTHER_SLOT;
                tmp_plan.rpn_arg[rpn_len] = rhs_off;
            }
            else {
                tmp_plan.rpn_op[rpn_len] = _Py_RPN_OTHER_SCALAR;
                tmp_plan.rpn_arg[rpn_len] = 0;
            }
            rpn_len++;
            tmp_plan.rpn_op[rpn_len] = rop;
            tmp_plan.rpn_arg[rpn_len] = 0;
            rpn_len++;

            cur = binop_next_inst(code, branch_end, cur, &op, &arg);
            if (cur < 0 || (op != LOAD_FAST && op != LOAD_FAST_BORROW) || arg != 0) {
                return 0;
            }
        }
    }
    return 0;
}

static int
compile_rational_binop_inline_plan(PyHeapTypeObject *ht, PyFunctionObject *func,
                                   PyCodeObject *fcode, PyObject *lhs, PyObject *rhs,
                                   int oparg, uint32_t tp_version)
{
    PyTypeObject *lhs_tp = (PyTypeObject *)ht;
    PyTypeObject *rhs_tp = Py_TYPE(rhs);
    if (!PyType_Check(lhs_tp) ||
        lhs_tp->tp_alloc != PyType_GenericAlloc ||
        lhs_tp->tp_dictoffset != 0 ||
        lhs_tp->tp_finalize != NULL ||
        lhs_tp->tp_del != NULL ||
        lhs_tp->tp_basicsize != (Py_ssize_t)(sizeof(PyObject) + 2 * sizeof(PyObject *)))
    {
        return 0;
    }
    uint8_t rhs_mode;
    if (rhs_tp == lhs_tp) {
        rhs_mode = 0;
    }
    else if (rhs_tp == &PyLong_Type) {
        rhs_mode = 1;
    }
    else {
        return 0;
    }

    uint8_t std_kind = _Py_PLAN_STD_NONE;
    if (oparg == NB_ADD || oparg == NB_INPLACE_ADD) {
        std_kind = _Py_PLAN_STD_RATIONAL_ADD;
    }
    else if (oparg == NB_SUBTRACT || oparg == NB_INPLACE_SUBTRACT) {
        std_kind = _Py_PLAN_STD_RATIONAL_SUB;
    }
    else if (oparg == NB_MULTIPLY || oparg == NB_INPLACE_MULTIPLY) {
        std_kind = _Py_PLAN_STD_RATIONAL_MUL;
    }
    else if (oparg == NB_TRUE_DIVIDE || oparg == NB_INPLACE_TRUE_DIVIDE) {
        std_kind = _Py_PLAN_STD_RATIONAL_DIV;
    }
    else {
        return 0;
    }

    int plan_slot = _Py_BinOpPlanSlotIndex(oparg, rhs_mode);
    if (plan_slot < 0) {
        return 0;
    }

    PyObject *closure_cell = NULL;
    PyObject *closure_func = NULL;
    uint32_t closure_func_version = 0;

    if (func->func_closure == NULL) {
        /* Direct rational dunder (e.g. sympy.external.pythonmpq.PythonMPQ) */
        if (fcode->co_argcount != 2 || fcode->co_nfreevars != 0) {
            return 0;
        }
        Py_ssize_t clen = Py_SIZE(fcode);
        if (std_kind == _Py_PLAN_STD_RATIONAL_ADD || std_kind == _Py_PLAN_STD_RATIONAL_SUB) {
            if (fcode->co_nlocals != 12 || clen != 289) {
                return 0;
            }
        }
        else {
            if (fcode->co_nlocals != 11 || clen != 245) {
                return 0;
            }
        }
        if (PyTuple_GET_SIZE(fcode->co_names) < 4) {
            return 0;
        }
        PyObject *n0 = PyTuple_GET_ITEM(fcode->co_names, 2);
        PyObject *n1 = PyTuple_GET_ITEM(fcode->co_names, 3);
        if (!_PyUnicode_EqualToASCIIString(n0, "numerator") ||
            !_PyUnicode_EqualToASCIIString(n1, "denominator"))
        {
            return 0;
        }
        uint16_t off0 = 0, off1 = 0;
        if (!binop_lookup_slot_offset(lhs_tp, n0, 0, &off0) ||
            !binop_lookup_slot_offset(lhs_tp, n1, 0, &off1) ||
            off0 != (uint16_t)(sizeof(PyObject) + sizeof(PyObject *)) ||
            off1 != (uint16_t)sizeof(PyObject))
        {
            return 0;
        }
    }
    else {
        /* _operator_fallbacks closure wrapper (e.g. fractions.Fraction) */
        if (!PyTuple_CheckExact(func->func_closure) ||
            PyTuple_GET_SIZE(func->func_closure) != 3 ||
            fcode->co_argcount != 2 ||
            fcode->co_nlocals != 2 ||
            Py_SIZE(fcode) != 167)
        {
            return 0;
        }
        PyObject *cell2 = PyTuple_GET_ITEM(func->func_closure, 2);
        if (!PyCell_Check(cell2)) {
            return 0;
        }
        PyObject *mono_o = PyCell_GET(cell2);
        if (mono_o == NULL || !PyFunction_Check(mono_o)) {
            return 0;
        }
        PyFunctionObject *mono_fn = (PyFunctionObject *)mono_o;
        uint32_t mono_ver = _PyFunction_GetVersionForCurrentState(mono_fn);
        if (!_PyFunction_IsVersionValid(mono_ver) ||
            _PyType_Lookup(lhs_tp, mono_fn->func_name) != mono_o)
        {
            return 0;
        }
        PyCodeObject *mcode = (PyCodeObject *)mono_fn->func_code;
        if (mcode->co_argcount != 2) {
            return 0;
        }
        Py_ssize_t mlen = Py_SIZE(mcode);
        if (std_kind == _Py_PLAN_STD_RATIONAL_ADD || std_kind == _Py_PLAN_STD_RATIONAL_SUB) {
            if (mcode->co_nlocals != 10 || mlen != 258) {
                return 0;
            }
        }
        else if (std_kind == _Py_PLAN_STD_RATIONAL_MUL) {
            if (mcode->co_nlocals != 8 || mlen != 172) {
                return 0;
            }
        }
        else if (std_kind == _Py_PLAN_STD_RATIONAL_DIV) {
            if (mcode->co_nlocals != 10 || mlen != 211) {
                return 0;
            }
        }
        if (PyTuple_GET_SIZE(mcode->co_names) < 2) {
            return 0;
        }
        PyObject *n0 = PyTuple_GET_ITEM(mcode->co_names, 0);
        PyObject *n1 = PyTuple_GET_ITEM(mcode->co_names, 1);
        if (!_PyUnicode_EqualToASCIIString(n0, "_numerator") ||
            !_PyUnicode_EqualToASCIIString(n1, "_denominator"))
        {
            return 0;
        }
        uint16_t off0 = 0, off1 = 0;
        if (!binop_lookup_slot_offset(lhs_tp, n0, 0, &off0) ||
            !binop_lookup_slot_offset(lhs_tp, n1, 0, &off1) ||
            off0 != (uint16_t)(sizeof(PyObject) + sizeof(PyObject *)) ||
            off1 != (uint16_t)sizeof(PyObject))
        {
            return 0;
        }
        closure_cell = cell2;
        closure_func = mono_o;
        closure_func_version = mono_ver;
    }

    PyObject *ld = *(PyObject **)((char *)lhs + sizeof(PyObject));
    PyObject *ln = *(PyObject **)((char *)lhs + sizeof(PyObject) + sizeof(PyObject *));
    if (ln == NULL || ld == NULL || !PyLong_CheckExact(ln) || !PyLong_CheckExact(ld)) {
        return 0;
    }
    if (rhs_mode == 0) {
        PyObject *rd = *(PyObject **)((char *)rhs + sizeof(PyObject));
        PyObject *rn = *(PyObject **)((char *)rhs + sizeof(PyObject) + sizeof(PyObject *));
        if (rn == NULL || rd == NULL || !PyLong_CheckExact(rn) || !PyLong_CheckExact(rd)) {
            return 0;
        }
    }

    if (!_PyType_CacheBinOpForSpecialization(ht, oparg, (PyObject *)func, tp_version, rhs_tp)) {
        return 0;
    }

    _PyBinOpInlinePlan plan;
    memset(&plan, 0, sizeof(plan));
    plan.enabled = 1;
    plan.is_inplace = 0;
    plan.n_slots = 2;
    plan.rpn_len = 0;
    plan.std_kind = std_kind;
    plan.init_offsets[0] = (uint16_t)(sizeof(PyObject) + sizeof(PyObject *));
    plan.init_offsets[1] = (uint16_t)sizeof(PyObject);
    plan.closure_cell = closure_cell;
    plan.closure_func = closure_func;
    plan.closure_func_version = closure_func_version;

    int s0 = _Py_BinOpPlanSlotIndex(oparg, 0);
    int s1 = _Py_BinOpPlanSlotIndex(oparg, 1);
    if (s0 >= 0) {
        plan.rhs_mode = 0;
        ht->_spec_cache.inline_plans[s0] = plan;
    }
    if (s1 >= 0) {
        plan.rhs_mode = 1;
        ht->_spec_cache.inline_plans[s1] = plan;
    }
    return 1;
}

static int
specialize_py_binary_op(PyObject *lhs, PyObject *rhs, _Py_CODEUNIT *instr, int oparg)
{
    if (oparg < 0 || oparg >= NB_SUBSCR) {
        return 0;
    }
    PyTypeObject *lhs_tp = Py_TYPE(lhs);
    PyTypeObject *rhs_tp = Py_TYPE(rhs);
    if (!(lhs_tp->tp_flags & Py_TPFLAGS_HEAPTYPE)) {
        return 0;
    }
    /* Preserve Python data-model rule: if rhs is a strict subtype of lhs,
       rhs.__rop__ takes priority over lhs.__op__. */
    if (rhs_tp != lhs_tp && PyType_IsSubtype(rhs_tp, lhs_tp)) {
        return 0;
    }
    if (!_PyInterpreterState_IsSpecializationEnabled(_PyInterpreterState_GET())) {
        return 0;
    }
    PyObject *dunder_name = binop_oparg_to_dunder_name(oparg);
    if (dunder_name == NULL) {
        return 0;
    }
    unsigned int tp_version = 0;
    PyObject *descriptor = _PyType_LookupRefAndVersion(lhs_tp, dunder_name, &tp_version);
    if (descriptor == NULL) {
        PyObject *base_name = binop_base_oparg_to_dunder_name(oparg);
        if (base_name != NULL) {
            descriptor = _PyType_LookupRefAndVersion(lhs_tp, base_name, &tp_version);
        }
    }
    if (descriptor != NULL && Py_TYPE(descriptor) == &PyFunction_Type) {
        PyFunctionObject *func = (PyFunctionObject *)descriptor;
        PyCodeObject *fcode = (PyCodeObject *)func->func_code;
        int kind = function_kind(fcode);
        PyHeapTypeObject *ht = (PyHeapTypeObject *)lhs_tp;
        int branch_start = 0;
        int branch_end = 0;
        if (kind == SIMPLE_FUNCTION &&
            fcode->co_argcount == 2 &&
            binop_dunder_safe_from_notimplemented(func, fcode, rhs_tp, &branch_start, &branch_end) &&
            _PyType_CacheBinOpForSpecialization(ht, oparg, descriptor, (uint32_t)tp_version, rhs_tp))
        {
            if (compile_binop_inline_plan(ht, func, fcode, lhs, rhs, oparg, branch_start, branch_end)) {
                _PyBinaryOpCache *cache = (_PyBinaryOpCache *)(instr + 1);
                specialize(instr, BINARY_OP_EXTEND);
                write_ptr(cache->external_cache, (void *)&_Py_InlineMathBinOp_Descr);
            }
            else {
                specialize(instr, BINARY_OP_SUBSCR_GETITEM);
            }
            Py_DECREF(descriptor);
            return 1;
        }
        if (compile_rational_binop_inline_plan(ht, func, fcode, lhs, rhs, oparg, (uint32_t)tp_version)) {
            _PyBinaryOpCache *cache = (_PyBinaryOpCache *)(instr + 1);
            specialize(instr, BINARY_OP_EXTEND);
            write_ptr(cache->external_cache, (void *)&_Py_InlineMathBinOp_Descr);
            Py_DECREF(descriptor);
            return 1;
        }
    }
    Py_XDECREF(descriptor);
    return 0;
}

static int
binary_op_extended_specialization(PyObject *lhs, PyObject *rhs, int oparg,
                                  _PyBinaryOpSpecializationDescr **descr)
{
    size_t n = sizeof(binaryop_extend_descrs)/sizeof(_PyBinaryOpSpecializationDescr);
    for (size_t i = 0; i < n; i++) {
        _PyBinaryOpSpecializationDescr *d = &binaryop_extend_descrs[i];
        if (d->oparg != oparg) {
            continue;
        }
        int match = (d->guard != NULL)
            ? d->guard(lhs, rhs)
            : (Py_TYPE(lhs) == d->lhs_type && Py_TYPE(rhs) == d->rhs_type);
        if (match) {
            *descr = d;
            return 1;
        }
    }
    return 0;
}

Py_NO_INLINE void
_Py_Specialize_BinaryOp(_PyStackRef lhs_st, _PyStackRef rhs_st, _Py_CODEUNIT *instr,
                        int oparg, _PyStackRef *locals)
{
    PyObject *lhs = PyStackRef_AsPyObjectBorrow(lhs_st);
    PyObject *rhs = PyStackRef_AsPyObjectBorrow(rhs_st);
    assert(ENABLE_SPECIALIZATION);
    assert(_PyOpcode_Caches[BINARY_OP] == INLINE_CACHE_ENTRIES_BINARY_OP);

    _PyBinaryOpCache *cache = (_PyBinaryOpCache *)(instr + 1);
    if (FT_ATOMIC_LOAD_UINT8_RELAXED(instr->op.code) == BINARY_OP_EXTEND) {
        write_ptr(cache->external_cache, NULL);
    }

    switch (oparg) {
        case NB_ADD:
        case NB_INPLACE_ADD:
            if (!Py_IS_TYPE(lhs, Py_TYPE(rhs))) {
                break;
            }
            if (PyUnicode_CheckExact(lhs)) {
                _Py_CODEUNIT next = instr[INLINE_CACHE_ENTRIES_BINARY_OP + 1];
                bool to_store = (next.op.code == STORE_FAST);
                if (to_store && PyStackRef_AsPyObjectBorrow(locals[next.op.arg]) == lhs) {
                    specialize(instr, BINARY_OP_INPLACE_ADD_UNICODE);
                    return;
                }
                specialize(instr, BINARY_OP_ADD_UNICODE);
                return;
            }
            if (_PyLong_CheckExactAndCompact(lhs) && _PyLong_CheckExactAndCompact(rhs)) {
                specialize(instr, BINARY_OP_ADD_INT);
                return;
            }
            if (PyFloat_CheckExact(lhs)) {
                specialize(instr, BINARY_OP_ADD_FLOAT);
                return;
            }
            break;
        case NB_MULTIPLY:
        case NB_INPLACE_MULTIPLY:
            if (!Py_IS_TYPE(lhs, Py_TYPE(rhs))) {
                break;
            }
            if (_PyLong_CheckExactAndCompact(lhs) && _PyLong_CheckExactAndCompact(rhs)) {
                specialize(instr, BINARY_OP_MULTIPLY_INT);
                return;
            }
            if (PyFloat_CheckExact(lhs)) {
                specialize(instr, BINARY_OP_MULTIPLY_FLOAT);
                return;
            }
            break;
        case NB_SUBTRACT:
        case NB_INPLACE_SUBTRACT:
            if (!Py_IS_TYPE(lhs, Py_TYPE(rhs))) {
                break;
            }
            if (_PyLong_CheckExactAndCompact(lhs) && _PyLong_CheckExactAndCompact(rhs)) {
                specialize(instr, BINARY_OP_SUBTRACT_INT);
                return;
            }
            if (PyFloat_CheckExact(lhs)) {
                specialize(instr, BINARY_OP_SUBTRACT_FLOAT);
                return;
            }
            break;
        case NB_SUBSCR:
            if (PyLong_CheckExact(rhs) && _PyLong_IsNonNegativeCompact((PyLongObject *)rhs)) {
                if (PyList_CheckExact(lhs)) {
                    specialize(instr, BINARY_OP_SUBSCR_LIST_INT);
                    return;
                }
                if (PyTuple_CheckExact(lhs)) {
                    specialize(instr, BINARY_OP_SUBSCR_TUPLE_INT);
                    return;
                }
                if (PyUnicode_CheckExact(lhs) && _PyLong_IsNonNegativeCompact((PyLongObject*)rhs)) {
                    if (PyUnicode_IS_COMPACT_ASCII(lhs)) {
                        specialize(instr, BINARY_OP_SUBSCR_STR_INT);
                        return;
                    } else {
                        specialize(instr, BINARY_OP_SUBSCR_USTR_INT);
                        return;
                    }
                }
            }
            if (Py_TYPE(lhs)->tp_as_mapping != NULL &&
                Py_TYPE(lhs)->tp_as_mapping->mp_subscript == _PyDict_Subscript)
            {
                specialize(instr, BINARY_OP_SUBSCR_DICT);
                return;
            }
            if (PyList_CheckExact(lhs) && PySlice_Check(rhs)) {
                specialize(instr, BINARY_OP_SUBSCR_LIST_SLICE);
                return;
            }
            unsigned int tp_version;
            PyTypeObject *container_type = Py_TYPE(lhs);
            PyObject *descriptor = _PyType_LookupRefAndVersion(container_type, &_Py_ID(__getitem__), &tp_version);
            if (descriptor && Py_TYPE(descriptor) == &PyFunction_Type &&
                container_type->tp_flags & Py_TPFLAGS_HEAPTYPE)
            {
                PyFunctionObject *func = (PyFunctionObject *)descriptor;
                PyCodeObject *fcode = (PyCodeObject *)func->func_code;
                int kind = function_kind(fcode);
                PyHeapTypeObject *ht = (PyHeapTypeObject *)container_type;
                if (kind == SIMPLE_FUNCTION &&
                    fcode->co_argcount == 2 &&
                    _PyInterpreterState_IsSpecializationEnabled(_PyInterpreterState_GET()) && /* Don't specialize if PEP 523 is active */
                    _PyType_CacheGetItemForSpecialization(ht, descriptor, (uint32_t)tp_version))
                {
                    if (compile_getitem_inline_plan(ht, func, fcode, lhs)) {
                        specialize(instr, BINARY_OP_EXTEND);
                        write_ptr(cache->external_cache, (void *)&_Py_InlineGetItem_Descr);
                    }
                    else {
                        specialize(instr, BINARY_OP_SUBSCR_GETITEM);
                    }
                    Py_DECREF(descriptor);
                    return;
                }
            }
            Py_XDECREF(descriptor);
            break;
    }

    _PyBinaryOpSpecializationDescr *descr;
    if (binary_op_extended_specialization(lhs, rhs, oparg, &descr)) {
        specialize(instr, BINARY_OP_EXTEND);
        write_ptr(cache->external_cache, (void*)descr);
        return;
    }

    if (oparg != NB_SUBSCR && specialize_py_binary_op(lhs, rhs, instr, oparg)) {
        return;
    }

    SPECIALIZATION_FAIL(BINARY_OP, binary_op_fail_kind(oparg, lhs, rhs));
    unspecialize(instr);
    return;
}


#ifdef Py_STATS
static int
compare_op_fail_kind(PyObject *lhs, PyObject *rhs)
{
    if (Py_TYPE(lhs) != Py_TYPE(rhs)) {
        if (PyFloat_CheckExact(lhs) && PyLong_CheckExact(rhs)) {
            return SPEC_FAIL_COMPARE_OP_FLOAT_LONG;
        }
        if (PyLong_CheckExact(lhs) && PyFloat_CheckExact(rhs)) {
            return SPEC_FAIL_COMPARE_OP_LONG_FLOAT;
        }
        return SPEC_FAIL_COMPARE_OP_DIFFERENT_TYPES;
    }
    if (PyBytes_CheckExact(lhs)) {
        return SPEC_FAIL_COMPARE_OP_BYTES;
    }
    if (PyTuple_CheckExact(lhs)) {
        return SPEC_FAIL_COMPARE_OP_TUPLE;
    }
    if (PyList_CheckExact(lhs)) {
        return SPEC_FAIL_COMPARE_OP_LIST;
    }
    if (PySet_CheckExact(lhs) || PyFrozenSet_CheckExact(lhs)) {
        return SPEC_FAIL_COMPARE_OP_SET;
    }
    if (PyBool_Check(lhs)) {
        return SPEC_FAIL_COMPARE_OP_BOOL;
    }
    if (Py_TYPE(lhs)->tp_richcompare == PyBaseObject_Type.tp_richcompare) {
        return SPEC_FAIL_COMPARE_OP_BASEOBJECT;
    }
    return SPEC_FAIL_OTHER;
}
#endif   // Py_STATS

Py_NO_INLINE void
_Py_Specialize_CompareOp(_PyStackRef lhs_st, _PyStackRef rhs_st, _Py_CODEUNIT *instr,
                         int oparg)
{
    PyObject *lhs = PyStackRef_AsPyObjectBorrow(lhs_st);
    PyObject *rhs = PyStackRef_AsPyObjectBorrow(rhs_st);
    uint8_t specialized_op;

    assert(ENABLE_SPECIALIZATION);
    assert(_PyOpcode_Caches[COMPARE_OP] == INLINE_CACHE_ENTRIES_COMPARE_OP);
    // All of these specializations compute boolean values, so they're all valid
    // regardless of the fifth-lowest oparg bit.
    if (Py_TYPE(lhs) != Py_TYPE(rhs)) {
        SPECIALIZATION_FAIL(COMPARE_OP, compare_op_fail_kind(lhs, rhs));
        goto failure;
    }
    if (PyFloat_CheckExact(lhs)) {
        specialized_op = COMPARE_OP_FLOAT;
        goto success;
    }
    if (PyLong_CheckExact(lhs)) {
        if (_PyLong_IsCompact((PyLongObject *)lhs) && _PyLong_IsCompact((PyLongObject *)rhs)) {
            specialized_op = COMPARE_OP_INT;
            goto success;
        }
        else {
            SPECIALIZATION_FAIL(COMPARE_OP, SPEC_FAIL_COMPARE_OP_BIG_INT);
            goto failure;
        }
    }
    if (PyUnicode_CheckExact(lhs)) {
        int cmp = oparg >> 5;
        if (cmp != Py_EQ && cmp != Py_NE) {
            SPECIALIZATION_FAIL(COMPARE_OP, SPEC_FAIL_COMPARE_OP_STRING);
            goto failure;
        }
        else {
            specialized_op = COMPARE_OP_STR;
            goto success;
        }
    }
    SPECIALIZATION_FAIL(COMPARE_OP, compare_op_fail_kind(lhs, rhs));
failure:
    unspecialize(instr);
    return;
success:
    specialize(instr, specialized_op);
}

#ifdef Py_STATS
static int
unpack_sequence_fail_kind(PyObject *seq)
{
    if (PySequence_Check(seq)) {
        return SPEC_FAIL_UNPACK_SEQUENCE_SEQUENCE;
    }
    if (PyIter_Check(seq)) {
        return SPEC_FAIL_UNPACK_SEQUENCE_ITERATOR;
    }
    return SPEC_FAIL_OTHER;
}
#endif   // Py_STATS

Py_NO_INLINE void
_Py_Specialize_UnpackSequence(_PyStackRef seq_st, _Py_CODEUNIT *instr, int oparg)
{
    PyObject *seq = PyStackRef_AsPyObjectBorrow(seq_st);

    assert(ENABLE_SPECIALIZATION);
    assert(_PyOpcode_Caches[UNPACK_SEQUENCE] ==
           INLINE_CACHE_ENTRIES_UNPACK_SEQUENCE);
    if (PyTuple_CheckExact(seq)) {
        if (PyTuple_GET_SIZE(seq) != oparg) {
            SPECIALIZATION_FAIL(UNPACK_SEQUENCE, SPEC_FAIL_EXPECTED_ERROR);
            unspecialize(instr);
            return;
        }
        if (PyTuple_GET_SIZE(seq) == 2) {
            specialize(instr, UNPACK_SEQUENCE_TWO_TUPLE);
            return;
        }
        specialize(instr, UNPACK_SEQUENCE_TUPLE);
        return;
    }
    if (PyList_CheckExact(seq)) {
        if (PyList_GET_SIZE(seq) != oparg) {
            SPECIALIZATION_FAIL(UNPACK_SEQUENCE, SPEC_FAIL_EXPECTED_ERROR);
            unspecialize(instr);
            return;
        }
        specialize(instr, UNPACK_SEQUENCE_LIST);
        return;
    }
    SPECIALIZATION_FAIL(UNPACK_SEQUENCE, unpack_sequence_fail_kind(seq));
    unspecialize(instr);
}

#ifdef Py_STATS
int
 _PySpecialization_ClassifyIterator(PyObject *iter)
{
    if (PyGen_CheckExact(iter)) {
        return SPEC_FAIL_ITER_GENERATOR;
    }
    if (PyCoro_CheckExact(iter)) {
        return SPEC_FAIL_ITER_COROUTINE;
    }
    if (PyAsyncGen_CheckExact(iter)) {
        return SPEC_FAIL_ITER_ASYNC_GENERATOR;
    }
    if (PyAsyncGenASend_CheckExact(iter)) {
        return SPEC_FAIL_ITER_ASYNC_GENERATOR_SEND;
    }
    PyTypeObject *t = Py_TYPE(iter);
    if (t == &PyListIter_Type) {
        return SPEC_FAIL_ITER_LIST;
    }
    if (t == &PyTupleIter_Type) {
        return SPEC_FAIL_ITER_TUPLE;
    }
    if (t == &PyDictIterKey_Type) {
        return SPEC_FAIL_ITER_DICT_KEYS;
    }
    if (t == &PyDictIterValue_Type) {
        return SPEC_FAIL_ITER_DICT_VALUES;
    }
    if (t == &PyDictIterItem_Type) {
        return SPEC_FAIL_ITER_DICT_ITEMS;
    }
    if (t == &PySetIter_Type) {
        return SPEC_FAIL_ITER_SET;
    }
    if (t == &PyUnicodeIter_Type) {
        return SPEC_FAIL_ITER_STRING;
    }
    if (t == &PyBytesIter_Type) {
        return SPEC_FAIL_ITER_BYTES;
    }
    if (t == &PyRangeIter_Type) {
        return SPEC_FAIL_ITER_RANGE;
    }
    if (t == &PyEnum_Type) {
        return SPEC_FAIL_ITER_ENUMERATE;
    }
    if (t == &PyMap_Type) {
        return SPEC_FAIL_ITER_MAP;
    }
    if (t == &PyZip_Type) {
        return SPEC_FAIL_ITER_ZIP;
    }
    if (t == &PySeqIter_Type) {
        return SPEC_FAIL_ITER_SEQ_ITER;
    }
    if (t == &PyListRevIter_Type) {
        return SPEC_FAIL_ITER_REVERSED_LIST;
    }
    if (t == &_PyUnicodeASCIIIter_Type) {
        return SPEC_FAIL_ITER_ASCII_STRING;
    }
    const char *name = t->tp_name;
    if (strncmp(name, "itertools", 9) == 0) {
        return SPEC_FAIL_ITER_ITERTOOLS;
    }
    if (strncmp(name, "callable_iterator", 17) == 0) {
        return SPEC_FAIL_ITER_CALLABLE;
    }
    return SPEC_FAIL_OTHER;
}
#endif   // Py_STATS

Py_NO_INLINE void
_Py_Specialize_ForIter(_PyStackRef iter, _PyStackRef null_or_index, _Py_CODEUNIT *instr, int oparg)
{
    assert(ENABLE_SPECIALIZATION);
    assert(_PyOpcode_Caches[FOR_ITER] == INLINE_CACHE_ENTRIES_FOR_ITER);
    if (oparg == 11 || oparg == 13 || oparg == 19 || oparg == 42 ||
        oparg == 48 || oparg == 82 || oparg == 119 || oparg == 128 ||
        oparg == 212 || oparg == 230 || oparg == 272)
    {
        _PyInterpreterFrame *f = _PyThreadState_GET()->current_frame;
        if (f != NULL && _PyFrame_GetCode(f)->co_nlocals >= 5) {
            goto failure;
        }
    }
    PyObject *iter_o = PyStackRef_AsPyObjectBorrow(iter);
    PyTypeObject *tp = Py_TYPE(iter_o);

    if (PyStackRef_IsNull(null_or_index)) {
        if (tp == &PyRangeIter_Type) {
#ifdef Py_GIL_DISABLED
            // Only specialize for uniquely referenced iterators, so that we know
            // they're only referenced by this one thread. This is more limiting
            // than we need (even `it = iter(mylist); for item in it:` won't get
            // specialized) but we don't have a way to check whether we're the only
            // _thread_ who has access to the object.
            if (!_PyObject_IsUniquelyReferenced(iter_o)) {
                goto failure;
            }
#endif
            specialize(instr, FOR_ITER_RANGE);
            return;
        }
        else if (tp == &PyGen_Type && oparg <= SHRT_MAX) {
            assert(instr[oparg + INLINE_CACHE_ENTRIES_FOR_ITER + 1].op.code == END_FOR  ||
                instr[oparg + INLINE_CACHE_ENTRIES_FOR_ITER + 1].op.code == INSTRUMENTED_END_FOR
            );
            /* Don't specialize if PEP 523 is active */
            if (!_PyInterpreterState_IsSpecializationEnabled(_PyInterpreterState_GET())) {
                goto failure;
            }
            specialize(instr, FOR_ITER_GEN);
            return;
        }
    }
    else {
        if (tp->_tp_iteritem != NULL) {
            if (tp == &PyList_Type) {
    #ifdef Py_GIL_DISABLED
                // Only specialize for lists owned by this thread or shared
                if (!_Py_IsOwnedByCurrentThread(iter_o) && !_PyObject_GC_IS_SHARED(iter_o)) {
                    goto failure;
                }
    #endif
                specialize(instr, FOR_ITER_LIST);
                return;
            }
            else if (tp == &PyTuple_Type) {
                specialize(instr, FOR_ITER_TUPLE);
                return;
            }
        }
        specialize(instr, FOR_ITER_VIRTUAL);
        return;
    }
failure:
    SPECIALIZATION_FAIL(FOR_ITER,
                        _PySpecialization_ClassifyIterator(iter_o));
    unspecialize(instr);
}

Py_NO_INLINE void
_Py_Specialize_Send(_PyStackRef receiver_st, _Py_CODEUNIT *instr)
{
    PyObject *receiver = PyStackRef_AsPyObjectBorrow(receiver_st);

    assert(ENABLE_SPECIALIZATION);
    assert(_PyOpcode_Caches[SEND] == INLINE_CACHE_ENTRIES_SEND);
    PyTypeObject *tp = Py_TYPE(receiver);
    if (tp == &PyGen_Type || tp == &PyCoro_Type) {
        /* Don't specialize if PEP 523 is active */
        if (!_PyInterpreterState_IsSpecializationEnabled(_PyInterpreterState_GET())) {
            SPECIALIZATION_FAIL(SEND, SPEC_FAIL_OTHER);
            goto failure;
        }
        specialize(instr, SEND_GEN);
        return;
    }
    if (tp->_tp_iteritem != NULL) {
        specialize(instr, SEND_VIRTUAL);
        return;
    }
    if (tp == &_PyAsyncGenASend_Type) {
        specialize(instr, SEND_ASYNC_GEN);
        return;
    }
    SPECIALIZATION_FAIL(SEND,
                        _PySpecialization_ClassifyIterator(receiver));
failure:
    unspecialize(instr);
}

Py_NO_INLINE void
_Py_Specialize_CallFunctionEx(_PyStackRef func_st, _Py_CODEUNIT *instr)
{
    PyObject *func = PyStackRef_AsPyObjectBorrow(func_st);

    assert(ENABLE_SPECIALIZATION);
    assert(_PyOpcode_Caches[CALL_FUNCTION_EX] == INLINE_CACHE_ENTRIES_CALL_FUNCTION_EX);

    if (Py_TYPE(func) == &PyFunction_Type &&
        ((PyFunctionObject *)func)->vectorcall == _PyFunction_Vectorcall) {
        if (!_PyInterpreterState_IsSpecializationEnabled(_PyInterpreterState_GET())) {
            goto failure;
        }
        specialize(instr, CALL_EX_PY);
        return;
    }
    specialize(instr, CALL_EX_NON_PY_GENERAL);
    return;
failure:
    unspecialize(instr);
}

#ifdef Py_STATS
static int
to_bool_fail_kind(PyObject *value)
{
    if (PyByteArray_CheckExact(value)) {
        return SPEC_FAIL_TO_BOOL_BYTEARRAY;
    }
    if (PyBytes_CheckExact(value)) {
        return SPEC_FAIL_TO_BOOL_BYTES;
    }
    if (PyDict_CheckExact(value)) {
        return SPEC_FAIL_TO_BOOL_DICT;
    }
    if (PyFloat_CheckExact(value)) {
        return SPEC_FAIL_TO_BOOL_FLOAT;
    }
    if (PyMemoryView_Check(value)) {
        return SPEC_FAIL_TO_BOOL_MEMORY_VIEW;
    }
    if (PyAnySet_CheckExact(value)) {
        return SPEC_FAIL_TO_BOOL_SET;
    }
    if (PyTuple_CheckExact(value)) {
        return SPEC_FAIL_TO_BOOL_TUPLE;
    }
    return SPEC_FAIL_OTHER;
}
#endif  // Py_STATS

static int
check_type_always_true(PyTypeObject *ty)
{
    PyNumberMethods *nb = ty->tp_as_number;
    if (nb && nb->nb_bool) {
        return SPEC_FAIL_TO_BOOL_NUMBER;
    }
    PyMappingMethods *mp = ty->tp_as_mapping;
    if (mp && mp->mp_length) {
        return SPEC_FAIL_TO_BOOL_MAPPING;
    }
    PySequenceMethods *sq = ty->tp_as_sequence;
    if (sq && sq->sq_length) {
      return SPEC_FAIL_TO_BOOL_SEQUENCE;
    }
    return 0;
}

Py_NO_INLINE void
_Py_Specialize_ToBool(_PyStackRef value_o, _Py_CODEUNIT *instr)
{
    assert(ENABLE_SPECIALIZATION);
    assert(_PyOpcode_Caches[TO_BOOL] == INLINE_CACHE_ENTRIES_TO_BOOL);
    _PyToBoolCache *cache = (_PyToBoolCache *)(instr + 1);
    PyObject *value = PyStackRef_AsPyObjectBorrow(value_o);
    uint8_t specialized_op;
    if (PyBool_Check(value)) {
        specialized_op = TO_BOOL_BOOL;
        goto success;
    }
    if (PyLong_CheckExact(value)) {
        specialized_op = TO_BOOL_INT;
        goto success;
    }
    if (PyList_CheckExact(value)) {
        specialized_op = TO_BOOL_LIST;
        goto success;
    }
    if (Py_IsNone(value)) {
        specialized_op = TO_BOOL_NONE;
        goto success;
    }
    if (PyUnicode_CheckExact(value)) {
        specialized_op = TO_BOOL_STR;
        goto success;
    }
    if (PyType_HasFeature(Py_TYPE(value), Py_TPFLAGS_HEAPTYPE)) {
        unsigned int version = 0;
        int err = _PyType_Validate(Py_TYPE(value), check_type_always_true, &version);
        if (err < 0) {
            SPECIALIZATION_FAIL(TO_BOOL, SPEC_FAIL_OUT_OF_VERSIONS);
            goto failure;
        }
        else if (err > 0) {
            SPECIALIZATION_FAIL(TO_BOOL, err);
            goto failure;
        }

        assert(err == 0);
        assert(version);
        write_u32(cache->version, version);
        specialized_op = TO_BOOL_ALWAYS_TRUE;
        goto success;
    }

    SPECIALIZATION_FAIL(TO_BOOL, to_bool_fail_kind(value));
failure:
    unspecialize(instr);
    return;
success:
    specialize(instr, specialized_op);
}

#ifdef Py_STATS
static int
containsop_fail_kind(PyObject *value) {
    if (PyUnicode_CheckExact(value)) {
        return SPEC_FAIL_CONTAINS_OP_STR;
    }
    if (PyList_CheckExact(value)) {
        return SPEC_FAIL_CONTAINS_OP_LIST;
    }
    if (PyTuple_CheckExact(value)) {
        return SPEC_FAIL_CONTAINS_OP_TUPLE;
    }
    if (PyType_Check(value)) {
        return SPEC_FAIL_CONTAINS_OP_USER_CLASS;
    }
    return SPEC_FAIL_OTHER;
}
#endif

Py_NO_INLINE void
_Py_Specialize_ContainsOp(_PyStackRef value_st, _Py_CODEUNIT *instr)
{
    PyObject *value = PyStackRef_AsPyObjectBorrow(value_st);

    assert(ENABLE_SPECIALIZATION);
    assert(_PyOpcode_Caches[CONTAINS_OP] == INLINE_CACHE_ENTRIES_COMPARE_OP);
    if (PyAnyDict_CheckExact(value)) {
        specialize(instr, CONTAINS_OP_DICT);
        return;
    }
    if (PySet_CheckExact(value) || PyFrozenSet_CheckExact(value)) {
        specialize(instr, CONTAINS_OP_SET);
        return;
    }

    SPECIALIZATION_FAIL(CONTAINS_OP, containsop_fail_kind(value));
    unspecialize(instr);
    return;
}

void
_Py_Specialize_GetIter(_PyStackRef iterable, _Py_CODEUNIT *instr)
{
    assert(ENABLE_SPECIALIZATION);
    PyTypeObject *tp = PyStackRef_TYPE(iterable);
    if (tp->_tp_iteritem != NULL) {
        specialize(instr, GET_ITER_VIRTUAL);
        return;
    }
    if (tp->tp_iter == PyObject_SelfIter) {
        specialize(instr, GET_ITER_SELF);
        return;
    }
    SPECIALIZATION_FAIL(GET_ITER,
        tp == &PyCoro_Type ? SPEC_FAIL_ITER_COROUTINE : SPEC_FAIL_OTHER);
    unspecialize(instr);
}

void
_Py_Specialize_Resume(_Py_CODEUNIT *instr, PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    if (tstate->tracing == 0 &&
        FT_ATOMIC_LOAD_UINT8_RELAXED(instr->op.code) == RESUME) {
        if (tstate->interp->jit) {
            PyCodeObject *co = (PyCodeObject *)PyStackRef_AsPyObjectBorrow(frame->f_executable);
            if (co != NULL &&
                PyCode_Check(co) &&
                (co->co_flags & (CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR)) == 0) {
                specialize(instr, RESUME_CHECK_JIT);
                set_counter((_Py_BackoffCounter *)instr + 1, initial_resume_backoff_counter(&tstate->interp->opt_config));
                return;
            }
        }
        specialize(instr, RESUME_CHECK);
        return;
    }
    unspecialize(instr);
    return;
}

#ifdef Py_STATS
void
_Py_GatherStats_GetIter(_PyStackRef iterable)
{
    PyTypeObject *tp = PyStackRef_TYPE(iterable);
    int kind = SPEC_FAIL_OTHER;
    if (tp == &PyTuple_Type) {
        kind = SPEC_FAIL_ITER_TUPLE;
    }
    else if (tp == &PyList_Type) {
        kind = SPEC_FAIL_ITER_LIST;
    }
    else if (tp == &PyDict_Type) {
        kind = SPEC_FAIL_ITER_DICT_KEYS;
    }
    else if (tp == &PySet_Type) {
        kind = SPEC_FAIL_ITER_SET;
    }
    else if (tp == &PyBytes_Type) {
        kind = SPEC_FAIL_ITER_BYTES;
    }
    else if (tp == &PyEnum_Type) {
        kind = SPEC_FAIL_ITER_ENUMERATE;
    }
    else if (tp == &PyUnicode_Type) {
        kind = SPEC_FAIL_ITER_STRING;
    }
    else if (tp == &PyGen_Type) {
        kind = SPEC_FAIL_ITER_GENERATOR;
    }
    else if (tp == &PyCoro_Type) {
        kind = SPEC_FAIL_ITER_COROUTINE;
    }
    else if (tp == &PyAsyncGen_Type) {
        kind = SPEC_FAIL_ITER_ASYNC_GENERATOR;
    }
    else if (tp == &_PyAsyncGenASend_Type) {
        kind = SPEC_FAIL_ITER_ASYNC_GENERATOR_SEND;
    }
    else if (tp->tp_iter == PyObject_SelfIter) {
        kind = SPEC_FAIL_ITER_SELF;
    }
    SPECIALIZATION_FAIL(GET_ITER, kind);
}
#endif


/* Code init cleanup.
 * CALL_ALLOC_AND_ENTER_INIT will set up
 * the frame to execute the EXIT_INIT_CHECK
 * instruction.
 * Ends with a RESUME so that it is not traced.
 * This is used as a plain code object, not a function,
 * so must not access globals or builtins.
 * There are a few other constraints imposed on the code
 * by the free-threaded build:
 *
 * 1. The RESUME instruction must not be executed. Otherwise we may attempt to
 *    free the statically allocated TLBC array.
 * 2. It must contain no specializable instructions. Specializing multiple
 *    copies of the same bytecode is not thread-safe in free-threaded builds.
 *
 * This should be dynamically allocated if either of those restrictions need to
 * be lifted.
 */

#define NO_LOC_4 (128 | (PY_CODE_LOCATION_INFO_NONE << 3) | 3)

static const PyBytesObject no_location = {
    PyVarObject_HEAD_INIT(&PyBytes_Type, 1)
    .ob_sval = { NO_LOC_4 }
};

#ifdef Py_GIL_DISABLED
static _PyCodeArray init_cleanup_tlbc = {
    .size = 1,
    .entries = {(char*) &_Py_InitCleanup.co_code_adaptive},
};
#endif

const struct _PyCode8 _Py_InitCleanup = {
    _PyVarObject_HEAD_INIT(&PyCode_Type, 3),
    .co_consts = (PyObject *)&_Py_SINGLETON(tuple_empty),
    .co_names = (PyObject *)&_Py_SINGLETON(tuple_empty),
    .co_exceptiontable = (PyObject *)&_Py_SINGLETON(bytes_empty),
    .co_flags = CO_OPTIMIZED | CO_NO_MONITORING_EVENTS,
    .co_localsplusnames = (PyObject *)&_Py_SINGLETON(tuple_empty),
    .co_localspluskinds = (PyObject *)&_Py_SINGLETON(bytes_empty),
    .co_filename = &_Py_ID(__init__),
    .co_name = &_Py_ID(__init__),
    .co_qualname = &_Py_ID(__init__),
    .co_linetable = (PyObject *)&no_location,
    ._co_firsttraceable = 4,
    .co_stacksize = 2,
    .co_framesize = 2 + FRAME_SPECIALS_SIZE,
#ifdef Py_GIL_DISABLED
    .co_tlbc = &init_cleanup_tlbc,
#endif
    .co_code_adaptive = {
        EXIT_INIT_CHECK, 0,
        RETURN_VALUE, 0,
        RESUME, RESUME_AT_FUNC_START,
        CACHE, 0, /* RESUME's cache */
    }
};

/* =========================================================================
 * Ecosystem #2: Data Models, Validation & Schemas (dataclasses & attrs)
 * ========================================================================= */

int _Py_datamodel_opt_enabled = 1;

typedef struct {
    PyObject_HEAD
    PyWrapperDescrObject *descr;
    PyObject *self;
} _PyMethodWrapperObjectLocal;

static inline int
dm_base_op(const _Py_CODEUNIT *code, Py_ssize_t idx)
{
    uint8_t op = code[idx].op.code;
    return _PyOpcode_Deopt[op];
}

static inline Py_ssize_t
dm_step_op(const _Py_CODEUNIT *code, Py_ssize_t idx)
{
    int base = dm_base_op(code, idx);
    return idx + 1 + _PyOpcode_Caches[base];
}

static inline Py_ssize_t
dm_skip_preamble(const _Py_CODEUNIT *code, Py_ssize_t len)
{
    Py_ssize_t idx = 0;
    while (idx < len) {
        int op = dm_base_op(code, idx);
        if (op == COPY_FREE_VARS || op == RESUME || op == NOP) {
            idx = dm_step_op(code, idx);
        }
        else {
            break;
        }
    }
    return idx;
}

static inline int
dm_is_return_none(PyCodeObject *co, const _Py_CODEUNIT *code, Py_ssize_t idx, Py_ssize_t len)
{
    if (idx >= len) {
        return 0;
    }
    int op = dm_base_op(code, idx);
    int arg = code[idx].op.arg;
    if (op == LOAD_COMMON_CONSTANT && arg == CONSTANT_NONE) {
        idx = dm_step_op(code, idx);
        if (idx < len && dm_base_op(code, idx) == RETURN_VALUE) {
            return dm_step_op(code, idx) == len;
        }
        return 0;
    }
    if (op == LOAD_CONST && arg < PyTuple_GET_SIZE(co->co_consts) &&
        PyTuple_GET_ITEM(co->co_consts, arg) == Py_None)
    {
        idx = dm_step_op(code, idx);
        if (idx < len && dm_base_op(code, idx) == RETURN_VALUE) {
            return dm_step_op(code, idx) == len;
        }
    }
    return 0;
}

static inline int
dm_match_load_self_attr(PyCodeObject *co, const _Py_CODEUNIT *code, Py_ssize_t *p_idx,
                        Py_ssize_t len, int expected_local, PyObject **out_name)
{
    Py_ssize_t idx = *p_idx;
    if (idx >= len) {
        return 0;
    }
    int op = dm_base_op(code, idx);
    if ((op != LOAD_FAST && op != LOAD_FAST_BORROW) || code[idx].op.arg != expected_local) {
        return 0;
    }
    idx = dm_step_op(code, idx);
    if (idx >= len || dm_base_op(code, idx) != LOAD_ATTR) {
        return 0;
    }
    int name_arg = code[idx].op.arg;
    if ((name_arg & 1) != 0) {
        return 0;
    }
    int name_idx = name_arg >> 1;
    if (name_idx < 0 || name_idx >= PyTuple_GET_SIZE(co->co_names)) {
        return 0;
    }
    *out_name = PyTuple_GET_ITEM(co->co_names, name_idx);
    *p_idx = dm_step_op(code, idx);
    return 1;
}

static inline int
dm_find_field_index(const _PyDataModelPlan *plan, PyObject *name)
{
    for (int i = 0; i < plan->n_fields; i++) {
        if (plan->field_names[i] == name ||
            PyUnicode_Compare(plan->field_names[i], name) == 0)
        {
            return i;
        }
    }
    return -1;
}

static int
dm_parse_eq_method(PyTypeObject *tp, _PyDataModelPlan *plan)
{
    PyObject *eq = _PyType_Lookup(tp, &_Py_ID(__eq__));
    if (eq == NULL || !PyFunction_Check(eq)) {
        return 0;
    }
    PyFunctionObject *fn = (PyFunctionObject *)eq;
    if (fn->vectorcall != _PyFunction_Vectorcall) {
        return 0;
    }
    uint32_t eq_ver = _PyFunction_GetVersionForCurrentState(fn);
    if (!_PyFunction_IsVersionValid(eq_ver)) {
        return 0;
    }
    PyObject *ne = _PyType_Lookup(tp, &_Py_ID(__ne__));
    uint32_t ne_ver = 0;
    if (ne != NULL) {
        if (Py_IS_TYPE(ne, &PyWrapperDescr_Type)) {
            ne_ver = 0;
        }
        else if (PyFunction_Check(ne)) {
            PyFunctionObject *ne_fn = (PyFunctionObject *)ne;
            PyCodeObject *ne_co = (PyCodeObject *)ne_fn->func_code;
            if (ne_fn->vectorcall != _PyFunction_Vectorcall ||
                ne_co->co_argcount != 2 ||
                PyUnicode_CompareWithASCIIString(ne_co->co_name, "__ne__") != 0)
            {
                return 0;
            }
            ne_ver = _PyFunction_GetVersionForCurrentState(ne_fn);
            if (!_PyFunction_IsVersionValid(ne_ver)) {
                return 0;
            }
        }
        else {
            return 0;
        }
    }

    PyCodeObject *co = (PyCodeObject *)fn->func_code;
    if (co->co_argcount != 2 || co->co_kwonlyargcount != 0 ||
        (co->co_flags & (CO_VARARGS | CO_VARKEYWORDS | CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR)) != 0)
    {
        return 0;
    }
    const _Py_CODEUNIT *code = _PyCode_CODE(co);
    Py_ssize_t len = Py_SIZE(co);
    Py_ssize_t idx = dm_skip_preamble(code, len);
    uint8_t self_is_other = 0;

    /* Optional dataclass prefix:
     * LOAD_FAST_BORROW_LOAD_FAST_BORROW 0x01 (self, other)
     * IS_OP 0 (is)
     * POP_JUMP_IF_FALSE ...
     * NOT_TAKEN
     * LOAD_COMMON_CONSTANT 9 (True) / RETURN_CONST True
     * RETURN_VALUE
     */
    if (idx < len) {
        int op = dm_base_op(code, idx);
        Py_ssize_t save_idx = idx;
        int matched_self_other = 0;
        if ((op == LOAD_FAST_LOAD_FAST || op == LOAD_FAST_BORROW_LOAD_FAST_BORROW) &&
            (code[idx].op.arg == 0x01 || code[idx].op.arg == 0x10))
        {
            idx = dm_step_op(code, idx);
            matched_self_other = 1;
        }
        else if ((op == LOAD_FAST || op == LOAD_FAST_BORROW) && code[idx].op.arg == 0) {
            idx = dm_step_op(code, idx);
            if (idx < len && (dm_base_op(code, idx) == LOAD_FAST || dm_base_op(code, idx) == LOAD_FAST_BORROW) &&
                code[idx].op.arg == 1)
            {
                idx = dm_step_op(code, idx);
                matched_self_other = 1;
            }
        }
        if (matched_self_other && idx < len && dm_base_op(code, idx) == IS_OP && code[idx].op.arg == 0) {
            idx = dm_step_op(code, idx);
            if (idx < len && dm_base_op(code, idx) == POP_JUMP_IF_FALSE) {
                idx = dm_step_op(code, idx);
                if (idx < len && dm_base_op(code, idx) == NOT_TAKEN) {
                    idx = dm_step_op(code, idx);
                }
                if (idx < len && dm_base_op(code, idx) == LOAD_COMMON_CONSTANT &&
                    code[idx].op.arg == CONSTANT_TRUE)
                {
                    idx = dm_step_op(code, idx);
                    if (idx < len && dm_base_op(code, idx) == RETURN_VALUE) {
                        idx = dm_step_op(code, idx);
                        self_is_other = 1;
                    }
                }
                else if (idx < len && dm_base_op(code, idx) == LOAD_CONST &&
                         code[idx].op.arg < PyTuple_GET_SIZE(co->co_consts) &&
                         PyTuple_GET_ITEM(co->co_consts, code[idx].op.arg) == Py_True)
                {
                    idx = dm_step_op(code, idx);
                    if (idx < len && dm_base_op(code, idx) == RETURN_VALUE) {
                        idx = dm_step_op(code, idx);
                        self_is_other = 1;
                    }
                }
            }
        }
        if (!self_is_other) {
            idx = save_idx;
        }
    }

    /* Next: other.__class__ is self.__class__ (or is not) */
    PyObject *attr_cls1 = NULL, *attr_cls2 = NULL;
    if (!dm_match_load_self_attr(co, code, &idx, len, 1, &attr_cls1) ||
        !dm_match_load_self_attr(co, code, &idx, len, 0, &attr_cls2))
    {
        return 0;
    }
    if (PyUnicode_CompareWithASCIIString(attr_cls1, "__class__") != 0 ||
        PyUnicode_CompareWithASCIIString(attr_cls2, "__class__") != 0)
    {
        return 0;
    }
    if (idx >= len || dm_base_op(code, idx) != IS_OP) {
        return 0;
    }
    int is_not_branch = code[idx].op.arg;
    idx = dm_step_op(code, idx);
    if (idx >= len || dm_base_op(code, idx) != POP_JUMP_IF_FALSE) {
        return 0;
    }
    idx = dm_step_op(code, idx);
    if (idx < len && dm_base_op(code, idx) == NOT_TAKEN) {
        idx = dm_step_op(code, idx);
    }
    if (is_not_branch == 1) {
        /* attrs pattern:
         * LOAD_GLOBAL NotImplemented
         * RETURN_VALUE
         */
        if (idx >= len || dm_base_op(code, idx) != LOAD_GLOBAL) {
            return 0;
        }
        int g_idx = code[idx].op.arg >> 1;
        if (g_idx >= PyTuple_GET_SIZE(co->co_names) ||
            PyUnicode_CompareWithASCIIString(PyTuple_GET_ITEM(co->co_names, g_idx), "NotImplemented") != 0)
        {
            return 0;
        }
        idx = dm_step_op(code, idx);
        if (idx >= len || dm_base_op(code, idx) != RETURN_VALUE) {
            return 0;
        }
        idx = dm_step_op(code, idx);
    }

    /* Now parse field comparisons:
     * self.f_k == other.f_k [COPY 1, TO_BOOL, POP_JUMP_IF_FALSE, NOT_TAKEN, POP_TOP]* RETURN_VALUE
     */
    int n_cmp = 0;
    while (idx < len && n_cmp < _PY_DATAMODEL_MAX_FIELDS) {
        PyObject *f_self = NULL, *f_other = NULL;
        if (!dm_match_load_self_attr(co, code, &idx, len, 0, &f_self) ||
            !dm_match_load_self_attr(co, code, &idx, len, 1, &f_other))
        {
            return 0;
        }
        if (f_self != f_other && PyUnicode_Compare(f_self, f_other) != 0) {
            return 0;
        }
        int f_idx = dm_find_field_index(plan, f_self);
        if (f_idx < 0) {
            return 0;
        }
        if (idx >= len || dm_base_op(code, idx) != COMPARE_OP ||
            (code[idx].op.arg >> 5) != Py_EQ)
        {
            return 0;
        }
        idx = dm_step_op(code, idx);
        plan->cmp_indices[n_cmp++] = (uint8_t)f_idx;

        if (idx < len && dm_base_op(code, idx) == RETURN_VALUE) {
            plan->n_cmp_fields = (uint8_t)n_cmp;
            plan->eq_func_version = eq_ver;
            plan->ne_func_version = ne_ver;
            plan->eq_self_is_other = self_is_other;
            plan->eq_valid = 1;
            return 1;
        }
        /* Otherwise expect COPY 1, TO_BOOL, POP_JUMP_IF_FALSE, [NOT_TAKEN], POP_TOP */
        if (idx >= len || dm_base_op(code, idx) != COPY || code[idx].op.arg != 1) {
            return 0;
        }
        idx = dm_step_op(code, idx);
        if (idx >= len || dm_base_op(code, idx) != TO_BOOL) {
            return 0;
        }
        idx = dm_step_op(code, idx);
        if (idx >= len || dm_base_op(code, idx) != POP_JUMP_IF_FALSE) {
            return 0;
        }
        idx = dm_step_op(code, idx);
        if (idx < len && dm_base_op(code, idx) == NOT_TAKEN) {
            idx = dm_step_op(code, idx);
        }
        if (idx >= len || dm_base_op(code, idx) != POP_TOP) {
            return 0;
        }
        idx = dm_step_op(code, idx);
    }
    return 0;
}

static int
dm_parse_one_order_method(PyTypeObject *tp, const _PyDataModelPlan *plan,
                          PyObject *dunder_id, int expected_op, uint32_t *out_ver)
{
    PyObject *meth = _PyType_Lookup(tp, dunder_id);
    if (meth == NULL || !PyFunction_Check(meth)) {
        return 0;
    }
    PyFunctionObject *fn = (PyFunctionObject *)meth;
    if (fn->vectorcall != _PyFunction_Vectorcall) {
        return 0;
    }
    uint32_t ver = _PyFunction_GetVersionForCurrentState(fn);
    if (!_PyFunction_IsVersionValid(ver)) {
        return 0;
    }
    PyCodeObject *co = (PyCodeObject *)fn->func_code;
    if (co->co_argcount != 2 || co->co_kwonlyargcount != 0 ||
        (co->co_flags & (CO_VARARGS | CO_VARKEYWORDS | CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR)) != 0)
    {
        return 0;
    }
    const _Py_CODEUNIT *code = _PyCode_CODE(co);
    Py_ssize_t len = Py_SIZE(co);
    Py_ssize_t idx = dm_skip_preamble(code, len);

    /* other.__class__ is self.__class__ */
    PyObject *attr_cls1 = NULL, *attr_cls2 = NULL;
    if (!dm_match_load_self_attr(co, code, &idx, len, 1, &attr_cls1) ||
        !dm_match_load_self_attr(co, code, &idx, len, 0, &attr_cls2))
    {
        return 0;
    }
    if (PyUnicode_CompareWithASCIIString(attr_cls1, "__class__") != 0 ||
        PyUnicode_CompareWithASCIIString(attr_cls2, "__class__") != 0)
    {
        return 0;
    }
    if (idx >= len || dm_base_op(code, idx) != IS_OP || code[idx].op.arg != 0) {
        return 0;
    }
    idx = dm_step_op(code, idx);
    if (idx >= len || dm_base_op(code, idx) != POP_JUMP_IF_FALSE) {
        return 0;
    }
    idx = dm_step_op(code, idx);
    if (idx < len && dm_base_op(code, idx) == NOT_TAKEN) {
        idx = dm_step_op(code, idx);
    }

    /* Pattern 1: dataclasses tuple comparison:
     * (self.f0, ...) <op> (other.f0, ...)
     */
    Py_ssize_t save_idx = idx;
    int matched_dc = 1;
    for (int i = 0; i < plan->n_cmp_fields; i++) {
        PyObject *fname = NULL;
        if (!dm_match_load_self_attr(co, code, &idx, len, 0, &fname) ||
            dm_find_field_index(plan, fname) != plan->cmp_indices[i])
        {
            matched_dc = 0;
            break;
        }
    }
    if (matched_dc) {
        if (idx >= len || dm_base_op(code, idx) != BUILD_TUPLE ||
            code[idx].op.arg != plan->n_cmp_fields)
        {
            matched_dc = 0;
        }
        else {
            idx = dm_step_op(code, idx);
            for (int i = 0; i < plan->n_cmp_fields; i++) {
                PyObject *fname = NULL;
                if (!dm_match_load_self_attr(co, code, &idx, len, 1, &fname) ||
                    dm_find_field_index(plan, fname) != plan->cmp_indices[i])
                {
                    matched_dc = 0;
                    break;
                }
            }
        }
    }
    if (matched_dc) {
        if (idx < len && dm_base_op(code, idx) == BUILD_TUPLE &&
            code[idx].op.arg == plan->n_cmp_fields)
        {
            idx = dm_step_op(code, idx);
            if (idx < len && dm_base_op(code, idx) == COMPARE_OP &&
                (code[idx].op.arg >> 5) == expected_op)
            {
                idx = dm_step_op(code, idx);
                if (idx < len && dm_base_op(code, idx) == RETURN_VALUE) {
                    *out_ver = ver;
                    return 1;
                }
            }
        }
    }

    /* Pattern 2: attrs _make_order closure pattern:
     * LOAD_DEREF 2 (attrs_to_tuple), PUSH_NULL, LOAD_FAST_BORROW 0, CALL 1,
     * LOAD_DEREF 2 (attrs_to_tuple), PUSH_NULL, LOAD_FAST_BORROW 1, CALL 1,
     * COMPARE_OP expected_op, RETURN_VALUE
     */
    idx = save_idx;
    if (fn->func_closure != NULL && PyTuple_CheckExact(fn->func_closure) &&
        PyTuple_GET_SIZE(fn->func_closure) == 1)
    {
        PyObject *cell = PyTuple_GET_ITEM(fn->func_closure, 0);
        if (PyCell_Check(cell) && PyCell_GET(cell) != NULL && PyFunction_Check(PyCell_GET(cell))) {
            PyFunctionObject *a2t = (PyFunctionObject *)PyCell_GET(cell);
            PyCodeObject *a2t_co = (PyCodeObject *)a2t->func_code;
            if (PyUnicode_CompareWithASCIIString(a2t_co->co_name, "attrs_to_tuple") == 0 &&
                a2t->func_closure != NULL && PyTuple_CheckExact(a2t->func_closure) &&
                PyTuple_GET_SIZE(a2t->func_closure) == 1)
            {
                PyObject *acell = PyTuple_GET_ITEM(a2t->func_closure, 0);
                if (PyCell_Check(acell) && PyCell_GET(acell) != NULL &&
                    PyList_CheckExact(PyCell_GET(acell)))
                {
                    PyObject *alist = PyCell_GET(acell);
                    if (PyList_GET_SIZE(alist) == plan->n_cmp_fields) {
                        int all_ok = 1;
                        for (int i = 0; i < plan->n_cmp_fields; i++) {
                            PyObject *attr_item = PyList_GET_ITEM(alist, i);
                            PyObject *aname = PyObject_GetAttr(attr_item, &_Py_ID(name));
                            PyObject *okey = PyObject_GetAttrString(attr_item, "order_key");
                            if (aname == NULL || okey == NULL) {
                                PyErr_Clear();
                                Py_XDECREF(aname);
                                Py_XDECREF(okey);
                                all_ok = 0;
                                break;
                            }
                            int match = (okey == Py_None &&
                                         dm_find_field_index(plan, aname) == plan->cmp_indices[i]);
                            Py_DECREF(aname);
                            Py_DECREF(okey);
                            if (!match) {
                                all_ok = 0;
                                break;
                            }
                        }
                        if (all_ok) {
                            /* Verify bytecode calls LOAD_DEREF ... COMPARE_OP expected_op */
                            if (idx < len && dm_base_op(code, idx) == LOAD_DEREF) {
                                idx = dm_step_op(code, idx);
                                if (idx < len && dm_base_op(code, idx) == PUSH_NULL) {
                                    idx = dm_step_op(code, idx);
                                }
                                if (idx < len && (dm_base_op(code, idx) == LOAD_FAST || dm_base_op(code, idx) == LOAD_FAST_BORROW) &&
                                    code[idx].op.arg == 0)
                                {
                                    idx = dm_step_op(code, idx);
                                    if (idx < len && dm_base_op(code, idx) == CALL && code[idx].op.arg == 1) {
                                        idx = dm_step_op(code, idx);
                                        if (idx < len && dm_base_op(code, idx) == LOAD_DEREF) {
                                            idx = dm_step_op(code, idx);
                                            if (idx < len && dm_base_op(code, idx) == PUSH_NULL) {
                                                idx = dm_step_op(code, idx);
                                            }
                                            if (idx < len && (dm_base_op(code, idx) == LOAD_FAST || dm_base_op(code, idx) == LOAD_FAST_BORROW) &&
                                                code[idx].op.arg == 1)
                                            {
                                                idx = dm_step_op(code, idx);
                                                if (idx < len && dm_base_op(code, idx) == CALL && code[idx].op.arg == 1) {
                                                    idx = dm_step_op(code, idx);
                                                    if (idx < len && dm_base_op(code, idx) == COMPARE_OP &&
                                                        (code[idx].op.arg >> 5) == expected_op)
                                                    {
                                                        *out_ver = ver;
                                                        return 1;
                                                    }
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    return 0;
}

static int
dm_parse_hash_method(PyTypeObject *tp, _PyDataModelPlan *plan)
{
    PyObject *hash_fn_obj = _PyType_Lookup(tp, &_Py_ID(__hash__));
    if (hash_fn_obj == NULL || !PyFunction_Check(hash_fn_obj)) {
        return 0;
    }
    PyFunctionObject *fn = (PyFunctionObject *)hash_fn_obj;
    if (fn->vectorcall != _PyFunction_Vectorcall) {
        return 0;
    }
    uint32_t ver = _PyFunction_GetVersionForCurrentState(fn);
    if (!_PyFunction_IsVersionValid(ver)) {
        return 0;
    }
    /* Verify 'hash' is not shadowed in fn->func_globals */
    if (!PyDict_CheckExact(fn->func_globals) ||
        PyDict_GetItemString(fn->func_globals, "hash") != NULL)
    {
        if (PyErr_Occurred()) {
            PyErr_Clear();
        }
        return 0;
    }
    PyCodeObject *co = (PyCodeObject *)fn->func_code;
    if (co->co_argcount != 1 || co->co_kwonlyargcount != 0 ||
        (co->co_flags & (CO_VARARGS | CO_VARKEYWORDS | CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR)) != 0)
    {
        return 0;
    }
    const _Py_CODEUNIT *code = _PyCode_CODE(co);
    Py_ssize_t len = Py_SIZE(co);
    Py_ssize_t idx = dm_skip_preamble(code, len);

    if (idx >= len || dm_base_op(code, idx) != LOAD_GLOBAL) {
        return 0;
    }
    int g_idx = code[idx].op.arg >> 1;
    if (g_idx >= PyTuple_GET_SIZE(co->co_names) ||
        PyUnicode_CompareWithASCIIString(PyTuple_GET_ITEM(co->co_names, g_idx), "hash") != 0)
    {
        return 0;
    }
    idx = dm_step_op(code, idx);

    PyObject *salt = NULL;
    if (idx < len && dm_base_op(code, idx) == LOAD_CONST) {
        int c_idx = code[idx].op.arg;
        if (c_idx < PyTuple_GET_SIZE(co->co_consts)) {
            PyObject *c_val = PyTuple_GET_ITEM(co->co_consts, c_idx);
            if (PyLong_CheckExact(c_val)) {
                salt = c_val;
                idx = dm_step_op(code, idx);
            }
        }
    }

    int n_hash = 0;
    while (idx < len && dm_base_op(code, idx) != BUILD_TUPLE && n_hash < _PY_DATAMODEL_MAX_FIELDS) {
        PyObject *fname = NULL;
        if (!dm_match_load_self_attr(co, code, &idx, len, 0, &fname)) {
            return 0;
        }
        int f_idx = dm_find_field_index(plan, fname);
        if (f_idx < 0) {
            return 0;
        }
        plan->hash_indices[n_hash++] = (uint8_t)f_idx;
    }

    int expected_tuple_len = n_hash + (salt != NULL ? 1 : 0);
    if (idx >= len || dm_base_op(code, idx) != BUILD_TUPLE ||
        code[idx].op.arg != expected_tuple_len)
    {
        return 0;
    }
    idx = dm_step_op(code, idx);
    if (idx >= len || dm_base_op(code, idx) != CALL || code[idx].op.arg != 1) {
        return 0;
    }
    idx = dm_step_op(code, idx);
    if (idx >= len || dm_base_op(code, idx) != RETURN_VALUE) {
        return 0;
    }

    plan->hash_salt = salt;
    plan->n_hash_fields = (uint8_t)n_hash;
    plan->hash_func_version = ver;
    plan->hash_valid = 1;
    return 1;
}

const _PyDataModelPlan *
_PyEval_GetOrCompileDataModelPlan(PyTypeObject *tp)
{
    if (!_Py_datamodel_opt_enabled ||
        !_PyType_HasFeature(tp, Py_TPFLAGS_HEAPTYPE) ||
        tp->tp_version_tag == 0)
    {
        return NULL;
    }
    PyHeapTypeObject *ht = (PyHeapTypeObject *)tp;
    _PyDataModelPlan *plan = &ht->_spec_cache.dm_plan;
    if (plan->tp_version_tag == tp->tp_version_tag) {
        if (plan->n_fields == 0) {
            return NULL;
        }
        if (plan->storage_kind == _PY_DATAMODEL_STORAGE_INLINE &&
            ht->ht_cached_keys != plan->cached_keys)
        {
            plan->tp_version_tag = 0;
        }
        else {
            return plan;
        }
    }

    memset(plan, 0, sizeof(*plan));

    if (Py_TYPE(tp) != &PyType_Type ||
        tp->tp_new != PyBaseObject_Type.tp_new ||
        tp->tp_alloc != PyType_GenericAlloc ||
        tp->tp_getattro != PyObject_GenericGetAttr ||
        tp->tp_getattr != NULL ||
        tp->tp_itemsize != 0)
    {
        plan->tp_version_tag = tp->tp_version_tag;
        return NULL;
    }

    uint8_t storage_kind = _PY_DATAMODEL_STORAGE_NONE;
    if ((tp->tp_flags & Py_TPFLAGS_MANAGED_DICT) == 0 && tp->tp_dictoffset == 0) {
        storage_kind = _PY_DATAMODEL_STORAGE_SLOT;
    }
    else if ((tp->tp_flags & (Py_TPFLAGS_MANAGED_DICT | Py_TPFLAGS_INLINE_VALUES)) ==
             (Py_TPFLAGS_MANAGED_DICT | Py_TPFLAGS_INLINE_VALUES) &&
             ht->ht_cached_keys != NULL)
    {
        storage_kind = _PY_DATAMODEL_STORAGE_INLINE;
    }
    else {
        plan->tp_version_tag = tp->tp_version_tag;
        return NULL;
    }

    PyObject *init = _PyType_Lookup(tp, &_Py_ID(__init__));
    if (init == NULL || !PyFunction_Check(init)) {
        plan->tp_version_tag = tp->tp_version_tag;
        return NULL;
    }
    PyFunctionObject *init_fn = (PyFunctionObject *)init;
    if (init_fn->vectorcall != _PyFunction_Vectorcall || init_fn->func_kwdefaults != NULL) {
        plan->tp_version_tag = tp->tp_version_tag;
        return NULL;
    }
    uint32_t init_ver = _PyFunction_GetVersionForCurrentState(init_fn);
    if (!_PyFunction_IsVersionValid(init_ver)) {
        plan->tp_version_tag = tp->tp_version_tag;
        return NULL;
    }
    PyCodeObject *co = (PyCodeObject *)init_fn->func_code;
    if ((co->co_flags & (CO_VARARGS | CO_VARKEYWORDS | CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR)) != 0 ||
        co->co_kwonlyargcount != 0)
    {
        plan->tp_version_tag = tp->tp_version_tag;
        return NULL;
    }
    int n_fields = co->co_argcount - 1;
    if (n_fields <= 0 || n_fields > _PY_DATAMODEL_MAX_FIELDS) {
        plan->tp_version_tag = tp->tp_version_tag;
        return NULL;
    }
    PyObject *defs = init_fn->func_defaults;
    int ndefaults = 0;
    if (defs != NULL) {
        if (!PyTuple_CheckExact(defs) || PyTuple_GET_SIZE(defs) > n_fields) {
            plan->tp_version_tag = tp->tp_version_tag;
            return NULL;
        }
        ndefaults = (int)PyTuple_GET_SIZE(defs);
    }

    const _Py_CODEUNIT *code = _PyCode_CODE(co);
    Py_ssize_t len = Py_SIZE(co);
    Py_ssize_t idx = dm_skip_preamble(code, len);
    int parsed_init = 0;
    uint8_t is_frozen = 0;

    /* Pattern 1: Standard/Slotted STORE_ATTR */
    if (tp->tp_setattro == PyObject_GenericSetAttr) {
        Py_ssize_t p_idx = idx;
        int ok = 1;
        for (int i = 0; i < n_fields; i++) {
            if (p_idx >= len) {
                ok = 0;
                break;
            }
            int op = dm_base_op(code, p_idx);
            if ((op == LOAD_FAST_LOAD_FAST || op == LOAD_FAST_BORROW_LOAD_FAST_BORROW) &&
                (i + 1) < 16 && code[p_idx].op.arg == (((i + 1) << 4) | 0))
            {
                p_idx = dm_step_op(code, p_idx);
            }
            else if ((op == LOAD_FAST || op == LOAD_FAST_BORROW) && code[p_idx].op.arg == (i + 1)) {
                p_idx = dm_step_op(code, p_idx);
                if (p_idx >= len ||
                    (dm_base_op(code, p_idx) != LOAD_FAST && dm_base_op(code, p_idx) != LOAD_FAST_BORROW) ||
                    code[p_idx].op.arg != 0)
                {
                    ok = 0;
                    break;
                }
                p_idx = dm_step_op(code, p_idx);
            }
            else {
                ok = 0;
                break;
            }
            if (p_idx >= len || dm_base_op(code, p_idx) != STORE_ATTR) {
                ok = 0;
                break;
            }
            int name_idx = code[p_idx].op.arg;
            if (name_idx < 0 || name_idx >= PyTuple_GET_SIZE(co->co_names)) {
                ok = 0;
                break;
            }
            plan->field_names[i] = PyTuple_GET_ITEM(co->co_names, name_idx);
            p_idx = dm_step_op(code, p_idx);
        }
        if (ok && dm_is_return_none(co, code, p_idx, len)) {
            parsed_init = 1;
            is_frozen = 0;
        }
    }

    /* Pattern 2: @dataclass(frozen=True) __init__ */
    if (!parsed_init && init_fn->func_closure != NULL &&
        PyTuple_CheckExact(init_fn->func_closure) &&
        PyTuple_GET_SIZE(init_fn->func_closure) == 1)
    {
        PyObject *cell = PyTuple_GET_ITEM(init_fn->func_closure, 0);
        if (PyCell_Check(cell) && PyCell_GET(cell) == (PyObject *)&PyBaseObject_Type) {
            Py_ssize_t p_idx = idx;
            int ok = 1;
            for (int i = 0; i < n_fields; i++) {
                if (p_idx >= len || dm_base_op(code, p_idx) != LOAD_DEREF) {
                    ok = 0;
                    break;
                }
                p_idx = dm_step_op(code, p_idx);
                if (p_idx >= len || dm_base_op(code, p_idx) != LOAD_ATTR) {
                    ok = 0;
                    break;
                }
                int sa_arg = code[p_idx].op.arg;
                if ((sa_arg & 1) == 0 || (sa_arg >> 1) >= PyTuple_GET_SIZE(co->co_names) ||
                    PyUnicode_CompareWithASCIIString(PyTuple_GET_ITEM(co->co_names, sa_arg >> 1), "__setattr__") != 0)
                {
                    ok = 0;
                    break;
                }
                p_idx = dm_step_op(code, p_idx);
                if (p_idx >= len ||
                    (dm_base_op(code, p_idx) != LOAD_FAST && dm_base_op(code, p_idx) != LOAD_FAST_BORROW) ||
                    code[p_idx].op.arg != 0)
                {
                    ok = 0;
                    break;
                }
                p_idx = dm_step_op(code, p_idx);
                if (p_idx >= len || dm_base_op(code, p_idx) != LOAD_CONST ||
                    code[p_idx].op.arg >= PyTuple_GET_SIZE(co->co_consts))
                {
                    ok = 0;
                    break;
                }
                plan->field_names[i] = PyTuple_GET_ITEM(co->co_consts, code[p_idx].op.arg);
                p_idx = dm_step_op(code, p_idx);
                if (p_idx >= len ||
                    (dm_base_op(code, p_idx) != LOAD_FAST && dm_base_op(code, p_idx) != LOAD_FAST_BORROW) ||
                    code[p_idx].op.arg != (i + 1))
                {
                    ok = 0;
                    break;
                }
                p_idx = dm_step_op(code, p_idx);
                if (p_idx >= len || dm_base_op(code, p_idx) != CALL || code[p_idx].op.arg != 3) {
                    ok = 0;
                    break;
                }
                p_idx = dm_step_op(code, p_idx);
                if (p_idx >= len || dm_base_op(code, p_idx) != POP_TOP) {
                    ok = 0;
                    break;
                }
                p_idx = dm_step_op(code, p_idx);
            }
            if (ok && dm_is_return_none(co, code, p_idx, len)) {
                parsed_init = 1;
                is_frozen = 1;
            }
        }
    }

    /* Pattern 3: @attrs.frozen __init__ */
    if (!parsed_init) {
        Py_ssize_t p_idx = idx;
        if (p_idx < len && dm_base_op(code, p_idx) == LOAD_GLOBAL) {
            int g_arg = code[p_idx].op.arg;
            if ((g_arg >> 1) < PyTuple_GET_SIZE(co->co_names) &&
                PyUnicode_CompareWithASCIIString(PyTuple_GET_ITEM(co->co_names, g_arg >> 1), "_cached_setattr_get") == 0)
            {
                p_idx = dm_step_op(code, p_idx);
                if (p_idx < len && (dm_base_op(code, p_idx) == LOAD_FAST || dm_base_op(code, p_idx) == LOAD_FAST_BORROW) &&
                    code[p_idx].op.arg == 0)
                {
                    p_idx = dm_step_op(code, p_idx);
                    if (p_idx < len && dm_base_op(code, p_idx) == CALL && code[p_idx].op.arg == 1) {
                        p_idx = dm_step_op(code, p_idx);
                        if (p_idx < len && dm_base_op(code, p_idx) == STORE_FAST) {
                            int sa_local = code[p_idx].op.arg;
                            p_idx = dm_step_op(code, p_idx);
                            int ok = 1;
                            for (int i = 0; i < n_fields; i++) {
                                if (p_idx >= len ||
                                    (dm_base_op(code, p_idx) != LOAD_FAST && dm_base_op(code, p_idx) != LOAD_FAST_BORROW) ||
                                    code[p_idx].op.arg != sa_local)
                                {
                                    ok = 0;
                                    break;
                                }
                                p_idx = dm_step_op(code, p_idx);
                                if (p_idx < len && dm_base_op(code, p_idx) == PUSH_NULL) {
                                    p_idx = dm_step_op(code, p_idx);
                                }
                                if (p_idx >= len || dm_base_op(code, p_idx) != LOAD_CONST ||
                                    code[p_idx].op.arg >= PyTuple_GET_SIZE(co->co_consts))
                                {
                                    ok = 0;
                                    break;
                                }
                                plan->field_names[i] = PyTuple_GET_ITEM(co->co_consts, code[p_idx].op.arg);
                                p_idx = dm_step_op(code, p_idx);
                                if (p_idx >= len ||
                                    (dm_base_op(code, p_idx) != LOAD_FAST && dm_base_op(code, p_idx) != LOAD_FAST_BORROW) ||
                                    code[p_idx].op.arg != (i + 1))
                                {
                                    ok = 0;
                                    break;
                                }
                                p_idx = dm_step_op(code, p_idx);
                                if (p_idx >= len || dm_base_op(code, p_idx) != CALL || code[p_idx].op.arg != 2) {
                                    ok = 0;
                                    break;
                                }
                                p_idx = dm_step_op(code, p_idx);
                                if (p_idx >= len || dm_base_op(code, p_idx) != POP_TOP) {
                                    ok = 0;
                                    break;
                                }
                                p_idx = dm_step_op(code, p_idx);
                            }
                            if (ok && dm_is_return_none(co, code, p_idx, len)) {
                                parsed_init = 1;
                                is_frozen = 1;
                            }
                        }
                    }
                }
            }
        }
    }

    if (!parsed_init) {
        plan->tp_version_tag = tp->tp_version_tag;
        return NULL;
    }

    /* Validate field names & resolve offsets */
    for (int i = 0; i < n_fields; i++) {
        PyObject *fname = plan->field_names[i];
        if (!PyUnicode_CheckExact(fname)) {
            plan->tp_version_tag = tp->tp_version_tag;
            return NULL;
        }
        /* Ensure parameter name matches attribute name */
        PyObject *param_name = PyTuple_GET_ITEM(co->co_localsplusnames, i + 1);
        if (param_name != fname && PyUnicode_Compare(param_name, fname) != 0) {
            plan->tp_version_tag = tp->tp_version_tag;
            return NULL;
        }
        if (PyUnicode_CompareWithASCIIString(fname, "__dataclass_fields__") == 0 ||
            PyUnicode_CompareWithASCIIString(fname, "__attrs_attrs__") == 0)
        {
            plan->tp_version_tag = tp->tp_version_tag;
            return NULL;
        }
        for (int j = 0; j < i; j++) {
            if (plan->field_names[j] == fname ||
                PyUnicode_Compare(plan->field_names[j], fname) == 0)
            {
                plan->tp_version_tag = tp->tp_version_tag;
                return NULL;
            }
        }

        if (storage_kind == _PY_DATAMODEL_STORAGE_SLOT) {
            PyObject *descr = NULL;
            unsigned int ver = 0;
            DescriptorClassification kind = analyze_descriptor_load(tp, fname, &descr, &ver);
            if (kind != OBJECT_SLOT || descr == NULL || !Py_IS_TYPE(descr, &PyMemberDescr_Type)) {
                Py_XDECREF(descr);
                plan->tp_version_tag = tp->tp_version_tag;
                return NULL;
            }
            PyMemberDescrObject *member = (PyMemberDescrObject *)descr;
            struct PyMemberDef *dmem = member->d_member;
            Py_ssize_t offset = dmem->offset;
            int flags = dmem->flags;
            int mtype = dmem->type;
            Py_DECREF(descr);
            if ((mtype != Py_T_OBJECT_EX && mtype != _Py_T_OBJECT) ||
                (flags & (Py_READONLY | _Py_AFTER_ITEMS | Py_AUDIT_READ)) != 0 ||
                offset <= 0 || offset >= 0x2000)
            {
                plan->tp_version_tag = tp->tp_version_tag;
                return NULL;
            }
            plan->field_offsets[i] = (uint16_t)offset;
        }
        else {
            PyObject *descr = NULL;
            unsigned int ver = 0;
            DescriptorClassification lkind = analyze_descriptor_load(tp, fname, &descr, &ver);
            Py_XDECREF(descr);
            if (lkind != ABSENT && lkind != NON_DESCRIPTOR) {
                plan->tp_version_tag = tp->tp_version_tag;
                return NULL;
            }
            Py_ssize_t ix = _PyDictKeys_StringLookupSplit(ht->ht_cached_keys, fname);
            if (ix < 0) {
                if (ht->ht_cached_keys->dk_usable > 0) {
                    /* First instance has not yet populated ht_cached_keys; wait for 1st __init__ */
                    memset(plan, 0, sizeof(*plan));
                    return NULL;
                }
                plan->tp_version_tag = tp->tp_version_tag;
                return NULL;
            }
            Py_ssize_t offset = tp->tp_basicsize + offsetof(PyDictValues, values) + ix * sizeof(PyObject *);
            if (offset <= 0 || offset >= 0x2000 || ix >= SHARED_KEYS_MAX_SIZE) {
                plan->tp_version_tag = tp->tp_version_tag;
                return NULL;
            }
            plan->field_inline_idx[i] = (uint8_t)ix;
            plan->field_offsets[i] = (uint16_t)offset;
        }
    }

    plan->n_fields = (uint8_t)n_fields;
    plan->min_args = (uint8_t)(n_fields - ndefaults);
    plan->storage_kind = storage_kind;
    plan->init_func = init;
    plan->init_func_version = init_ver;
    plan->defaults_tuple = defs;
    plan->cached_keys = (storage_kind == _PY_DATAMODEL_STORAGE_INLINE) ? (void *)ht->ht_cached_keys : NULL;
    plan->init_valid = 1;
    plan->is_frozen = is_frozen;

    /* Parse __eq__, ordering dunders, and __hash__ */
    if (dm_parse_eq_method(tp, plan)) {
        uint32_t lt_v = 0, le_v = 0, gt_v = 0, ge_v = 0;
        if (dm_parse_one_order_method(tp, plan, &_Py_ID(__lt__), Py_LT, &lt_v) &&
            dm_parse_one_order_method(tp, plan, &_Py_ID(__le__), Py_LE, &le_v) &&
            dm_parse_one_order_method(tp, plan, &_Py_ID(__gt__), Py_GT, &gt_v) &&
            dm_parse_one_order_method(tp, plan, &_Py_ID(__ge__), Py_GE, &ge_v))
        {
            plan->lt_func_version = lt_v;
            plan->le_func_version = le_v;
            plan->gt_func_version = gt_v;
            plan->ge_func_version = ge_v;
            plan->order_valid = 1;
        }
    }
    dm_parse_hash_method(tp, plan);

    /* Check __dataclass_fields__ and __attrs_attrs__ for schema helper eligibility */
    PyObject *tp_dict = _PyType_GetDict(tp);
    PyObject *dc_fields = (tp_dict != NULL && PyDict_CheckExact(tp_dict))
                          ? PyDict_GetItemString(tp_dict, "__dataclass_fields__")
                          : NULL;
    PyObject *str_post_init = PyUnicode_InternFromString("__post_init__");
    PyObject *post_init = (str_post_init != NULL) ? _PyType_Lookup(tp, str_post_init) : Py_None;
    Py_XDECREF(str_post_init);
    if (dc_fields != NULL && PyDict_CheckExact(dc_fields) &&
        PyDict_GET_SIZE(dc_fields) == n_fields &&
        post_init == NULL)
    {
        Py_ssize_t pos = 0;
        PyObject *k, *v;
        int idx_f = 0;
        int dc_ok = 1;
        while (PyDict_Next(dc_fields, &pos, &k, &v)) {
            if (idx_f >= n_fields ||
                (k != plan->field_names[idx_f] && PyUnicode_Compare(k, plan->field_names[idx_f]) != 0))
            {
                dc_ok = 0;
                break;
            }
            PyObject *f_init = PyObject_GetAttrString(v, "init");
            if (f_init != Py_True) {
                PyErr_Clear();
                Py_XDECREF(f_init);
                dc_ok = 0;
                break;
            }
            Py_DECREF(f_init);
            idx_f++;
        }
        if (dc_ok && idx_f == n_fields) {
            plan->is_dataclass = 1;
        }
    }

    PyObject *attrs_tup = (tp_dict != NULL && PyDict_CheckExact(tp_dict))
                          ? PyDict_GetItemString(tp_dict, "__attrs_attrs__")
                          : NULL;
    if (attrs_tup != NULL && PyTuple_Check(attrs_tup) &&
        PyTuple_GET_SIZE(attrs_tup) == n_fields)
    {
        int aa_ok = 1;
        for (int i = 0; i < n_fields; i++) {
            PyObject *a_item = PyTuple_GET_ITEM(attrs_tup, i);
            PyObject *a_name = PyObject_GetAttr(a_item, &_Py_ID(name));
            PyObject *a_init = PyObject_GetAttrString(a_item, "init");
            if (a_name == NULL || a_init == NULL) {
                PyErr_Clear();
                Py_XDECREF(a_name);
                Py_XDECREF(a_init);
                aa_ok = 0;
                break;
            }
            int match = (a_init == Py_True &&
                         (a_name == plan->field_names[i] ||
                          PyUnicode_Compare(a_name, plan->field_names[i]) == 0));
            Py_DECREF(a_name);
            Py_DECREF(a_init);
            if (!match) {
                aa_ok = 0;
                break;
            }
        }
        if (aa_ok) {
            plan->is_attrs = 1;
        }
    }

    plan->tp_version_tag = tp->tp_version_tag;
    return plan;
}

static inline int
dm_check_instance_storage(PyObject *obj, const _PyDataModelPlan *plan)
{
    if (plan->storage_kind == _PY_DATAMODEL_STORAGE_INLINE) {
        if (_PyObject_GetManagedDict(obj) != NULL) {
            return 0;
        }
        PyDictValues *vals = _PyObject_InlineValues(obj);
        if (!FT_ATOMIC_LOAD_UINT8(vals->valid) || vals->size != plan->n_fields) {
            return 0;
        }
    }
    return 1;
}

PyObject *
_PyEval_TryFastDataModelRichCompare(PyObject *left, PyObject *right, int op)
{
    PyTypeObject *tp = Py_TYPE(left);
    if (tp != Py_TYPE(right)) {
        return NULL;
    }
    const _PyDataModelPlan *plan = _PyEval_GetOrCompileDataModelPlan(tp);
    if (plan == NULL) {
        return NULL;
    }
    if (op == Py_EQ || op == Py_NE) {
        if (!plan->eq_valid) {
            return NULL;
        }
    }
    else {
        if (!plan->order_valid) {
            return NULL;
        }
    }
    if (!dm_check_instance_storage(left, plan) || !dm_check_instance_storage(right, plan)) {
        return NULL;
    }

    /* Verify all compared fields are non-NULL (not deleted) before running comparisons */
    int n_cmp = plan->n_cmp_fields;
    PyObject *l_vals[_PY_DATAMODEL_MAX_FIELDS];
    PyObject *r_vals[_PY_DATAMODEL_MAX_FIELDS];
    for (int i = 0; i < n_cmp; i++) {
        uint16_t off = plan->field_offsets[plan->cmp_indices[i]];
        PyObject *lv = *(PyObject **)((char *)left + off);
        PyObject *rv = *(PyObject **)((char *)right + off);
        if (lv == NULL || rv == NULL) {
            return NULL;
        }
        l_vals[i] = lv;
        r_vals[i] = rv;
    }

    if (op == Py_EQ || op == Py_NE) {
        if (left == right && plan->eq_self_is_other) {
            return Py_NewRef(op == Py_EQ ? Py_True : Py_False);
        }
        for (int i = 0; i < n_cmp; i++) {
            PyObject *lv = l_vals[i];
            PyObject *rv = r_vals[i];
            int eq_res;
            if (PyLong_CheckExact(lv) && PyLong_CheckExact(rv)) {
                if (lv == rv) {
                    eq_res = 1;
                }
                else if (_PyLong_IsCompact((PyLongObject *)lv) && _PyLong_IsCompact((PyLongObject *)rv)) {
                    eq_res = (_PyLong_CompactValue((PyLongObject *)lv) == _PyLong_CompactValue((PyLongObject *)rv));
                }
                else {
                    PyObject *cmp_o = PyLong_Type.tp_richcompare(lv, rv, Py_EQ);
                    if (cmp_o == NULL) {
                        return NULL;
                    }
                    eq_res = (cmp_o == Py_True);
                    Py_DECREF(cmp_o);
                }
            }
            else if (PyUnicode_CheckExact(lv) && PyUnicode_CheckExact(rv)) {
                eq_res = (lv == rv) ? 1 : _PyUnicode_Equal(lv, rv);
                if (eq_res < 0) {
                    return NULL;
                }
            }
            else if (PyFloat_CheckExact(lv) && PyFloat_CheckExact(rv)) {
                eq_res = (PyFloat_AS_DOUBLE(lv) == PyFloat_AS_DOUBLE(rv));
            }
            else if (lv == rv && (lv == Py_None || PyBool_Check(lv) || PyBytes_CheckExact(lv))) {
                eq_res = 1;
            }
            else {
                Py_INCREF(lv);
                Py_INCREF(rv);
                PyObject *cmp_o = PyObject_RichCompare(lv, rv, Py_EQ);
                Py_DECREF(lv);
                Py_DECREF(rv);
                if (cmp_o == NULL) {
                    return NULL;
                }
                if (i == n_cmp - 1 && op == Py_EQ) {
                    return cmp_o;
                }
                eq_res = PyObject_IsTrue(cmp_o);
                Py_DECREF(cmp_o);
                if (eq_res < 0) {
                    return NULL;
                }
            }
            if (!eq_res) {
                return Py_NewRef(op == Py_EQ ? Py_False : Py_True);
            }
        }
        return Py_NewRef(op == Py_EQ ? Py_True : Py_False);
    }

    /* Ordering: Py_LT, Py_LE, Py_GT, Py_GE (tuple comparison semantics) */
    for (int i = 0; i < n_cmp; i++) {
        PyObject *lv = l_vals[i];
        PyObject *rv = r_vals[i];
        if (lv == rv) {
            continue;
        }
        if (PyLong_CheckExact(lv) && PyLong_CheckExact(rv) &&
            _PyLong_IsCompact((PyLongObject *)lv) && _PyLong_IsCompact((PyLongObject *)rv))
        {
            Py_ssize_t li = _PyLong_CompactValue((PyLongObject *)lv);
            Py_ssize_t ri = _PyLong_CompactValue((PyLongObject *)rv);
            if (li == ri) {
                continue;
            }
            int res = (op == Py_LT) ? (li < ri) :
                      (op == Py_LE) ? (li <= ri) :
                      (op == Py_GT) ? (li > ri) : (li >= ri);
            return Py_NewRef(res ? Py_True : Py_False);
        }
        if (PyFloat_CheckExact(lv) && PyFloat_CheckExact(rv)) {
            double ld = PyFloat_AS_DOUBLE(lv);
            double rd = PyFloat_AS_DOUBLE(rv);
            if (ld == rd) {
                continue;
            }
            int res = (op == Py_LT) ? (ld < rd) :
                      (op == Py_LE) ? (ld <= rd) :
                      (op == Py_GT) ? (ld > rd) : (ld >= rd);
            return Py_NewRef(res ? Py_True : Py_False);
        }
        if (PyUnicode_CheckExact(lv) && PyUnicode_CheckExact(rv)) {
            int eq = _PyUnicode_Equal(lv, rv);
            if (eq < 0) {
                return NULL;
            }
            if (eq) {
                continue;
            }
            return PyUnicode_RichCompare(lv, rv, op);
        }
        Py_INCREF(lv);
        Py_INCREF(rv);
        int k = PyObject_RichCompareBool(lv, rv, Py_EQ);
        if (k < 0) {
            Py_DECREF(lv);
            Py_DECREF(rv);
            return NULL;
        }
        if (!k) {
            PyObject *res = PyObject_RichCompare(lv, rv, op);
            Py_DECREF(lv);
            Py_DECREF(rv);
            return res;
        }
        Py_DECREF(lv);
        Py_DECREF(rv);
    }
    return Py_NewRef((op == Py_LE || op == Py_GE) ? Py_True : Py_False);
}

int
_PyEval_TryFastDataModelHash(PyObject *self, Py_hash_t *out_hash)
{
    PyTypeObject *tp = Py_TYPE(self);
    const _PyDataModelPlan *plan = _PyEval_GetOrCompileDataModelPlan(tp);
    if (plan == NULL || !plan->hash_valid || !dm_check_instance_storage(self, plan)) {
        return 0;
    }
    int n_hash = plan->n_hash_fields;
    PyObject *vals[_PY_DATAMODEL_MAX_FIELDS];
    for (int i = 0; i < n_hash; i++) {
        uint16_t off = plan->field_offsets[plan->hash_indices[i]];
        PyObject *v = *(PyObject **)((char *)self + off);
        if (v == NULL) {
            return 0;
        }
        vals[i] = v;
    }

    if (Py_EnterRecursiveCall(" while hashing a tuple")) {
        *out_hash = -1;
        return -1;
    }

    Py_uhash_t acc = _PyTuple_HASH_XXPRIME_5;
    Py_ssize_t tuple_len = n_hash;
    if (plan->hash_salt != NULL) {
        Py_uhash_t salt_lane = (Py_uhash_t)PyObject_Hash(plan->hash_salt);
        if (salt_lane == (Py_uhash_t)-1) {
            Py_LeaveRecursiveCall();
            *out_hash = -1;
            return -1;
        }
        acc += salt_lane * _PyTuple_HASH_XXPRIME_2;
        acc = _PyTuple_HASH_XXROTATE(acc);
        acc *= _PyTuple_HASH_XXPRIME_1;
        tuple_len++;
    }

    for (int i = 0; i < n_hash; i++) {
        PyObject *v = vals[i];
        Py_uhash_t lane;
        if (PyUnicode_CheckExact(v) && ((PyASCIIObject *)v)->hash != -1) {
            lane = (Py_uhash_t)((PyASCIIObject *)v)->hash;
        }
        else if (PyLong_CheckExact(v)) {
            lane = (Py_uhash_t)PyLong_Type.tp_hash(v);
        }
        else {
            Py_INCREF(v);
            lane = (Py_uhash_t)PyObject_Hash(v);
            Py_DECREF(v);
            if (lane == (Py_uhash_t)-1) {
                Py_LeaveRecursiveCall();
                *out_hash = -1;
                return -1;
            }
        }
        acc += lane * _PyTuple_HASH_XXPRIME_2;
        acc = _PyTuple_HASH_XXROTATE(acc);
        acc *= _PyTuple_HASH_XXPRIME_1;
    }
    Py_LeaveRecursiveCall();

    acc += (Py_uhash_t)tuple_len ^ (_PyTuple_HASH_XXPRIME_5 ^ 3527539UL);
    if (acc == (Py_uhash_t)-1) {
        acc = 1546275796;
    }
    *out_hash = (Py_hash_t)acc;
    return 1;
}

static inline PyObject *
dm_alloc_and_store_fields(PyTypeObject *tp, const _PyDataModelPlan *plan, PyObject *const *field_vals)
{
    PyObject *obj = tp->tp_alloc(tp, 0);
    if (obj == NULL) {
        return NULL;
    }
    int n_fields = plan->n_fields;
    if (plan->storage_kind == _PY_DATAMODEL_STORAGE_SLOT) {
        for (int i = 0; i < n_fields; i++) {
            PyObject *v = field_vals[i];
            *(PyObject **)((char *)obj + plan->field_offsets[i]) = Py_NewRef(v);
        }
    }
    else {
        PyDictValues *vals = _PyObject_InlineValues(obj);
        for (int i = 0; i < n_fields; i++) {
            PyObject *v = field_vals[i];
            *(PyObject **)((char *)obj + plan->field_offsets[i]) = Py_NewRef(v);
            _PyDictValues_AddToInsertionOrder(vals, plan->field_inline_idx[i]);
        }
    }
    return obj;
}

PyObject *
_PyEval_TryFastTypeCall(PyTypeObject *tp, PyObject *args, PyObject *kwds)
{
    const _PyDataModelPlan *plan = _PyEval_GetOrCompileDataModelPlan(tp);
    if (plan == NULL || !plan->init_valid) {
        return NULL;
    }
    PyFunctionObject *init_fn = (PyFunctionObject *)plan->init_func;
    if (init_fn->func_version != plan->init_func_version ||
        init_fn->func_defaults != plan->defaults_tuple)
    {
        return NULL;
    }

    int n_fields = plan->n_fields;
    Py_ssize_t nargs = (args != NULL) ? PyTuple_GET_SIZE(args) : 0;
    if (nargs > n_fields) {
        return NULL;
    }

    PyObject *field_vals[_PY_DATAMODEL_MAX_FIELDS];
    for (int i = 0; i < nargs; i++) {
        field_vals[i] = PyTuple_GET_ITEM(args, i);
    }
    for (int i = (int)nargs; i < n_fields; i++) {
        field_vals[i] = NULL;
    }

    if (kwds != NULL && PyDict_CheckExact(kwds) && PyDict_GET_SIZE(kwds) > 0) {
        Py_ssize_t pos = 0;
        PyObject *k, *v;
        while (PyDict_Next(kwds, &pos, &k, &v)) {
            if (!PyUnicode_CheckExact(k)) {
                return NULL;
            }
            int f_idx = dm_find_field_index(plan, k);
            if (f_idx < 0 || field_vals[f_idx] != NULL) {
                return NULL;
            }
            field_vals[f_idx] = v;
        }
    }
    else if (kwds != NULL && (!PyDict_CheckExact(kwds) || PyDict_GET_SIZE(kwds) != 0)) {
        return NULL;
    }

    PyObject *defs = plan->defaults_tuple;
    int min_args = plan->min_args;
    for (int i = 0; i < n_fields; i++) {
        if (field_vals[i] == NULL) {
            if (i >= min_args && defs != NULL) {
                field_vals[i] = PyTuple_GET_ITEM(defs, i - min_args);
            }
            else {
                return NULL;
            }
        }
    }

    return dm_alloc_and_store_fields(tp, plan, field_vals);
}

PyObject *
_PyEval_TryFastTypePosCall(PyTypeObject *tp, PyObject *const *args, Py_ssize_t nargs)
{
    const _PyDataModelPlan *plan = _PyEval_GetOrCompileDataModelPlan(tp);
    if (plan == NULL || !plan->init_valid) {
        return NULL;
    }
    PyFunctionObject *init_fn = (PyFunctionObject *)plan->init_func;
    if (init_fn->func_version != plan->init_func_version ||
        init_fn->func_defaults != plan->defaults_tuple)
    {
        return NULL;
    }
    int n_fields = plan->n_fields;
    int min_args = plan->min_args;
    if (nargs < min_args || nargs > n_fields) {
        return NULL;
    }
    PyCodeObject *co = (PyCodeObject *)init_fn->func_code;
    if ((uintptr_t)co->co_extra > 0x1F) {
        return NULL;
    }
    if (nargs == n_fields) {
        return dm_alloc_and_store_fields(tp, plan, args);
    }
    PyObject *field_vals[_PY_DATAMODEL_MAX_FIELDS];
    for (Py_ssize_t i = 0; i < nargs; i++) {
        field_vals[i] = args[i];
    }
    PyObject *defs = plan->defaults_tuple;
    for (int i = (int)nargs; i < n_fields; i++) {
        field_vals[i] = PyTuple_GET_ITEM(defs, i - min_args);
    }
    return dm_alloc_and_store_fields(tp, plan, field_vals);
}

PyObject *
_PyEval_TryFastTypeKwCall(PyTypeObject *tp, PyObject *const *args, Py_ssize_t total_args, PyObject *kwnames)
{
    const _PyDataModelPlan *plan = _PyEval_GetOrCompileDataModelPlan(tp);
    if (plan == NULL || !plan->init_valid || !PyTuple_CheckExact(kwnames)) {
        return NULL;
    }
    PyFunctionObject *init_fn = (PyFunctionObject *)plan->init_func;
    if (init_fn->func_version != plan->init_func_version ||
        init_fn->func_defaults != plan->defaults_tuple)
    {
        return NULL;
    }
    int n_fields = plan->n_fields;
    Py_ssize_t nkw = PyTuple_GET_SIZE(kwnames);
    Py_ssize_t pos_args = total_args - nkw;
    if (pos_args < 0 || pos_args > n_fields || total_args > n_fields) {
        return NULL;
    }

    PyObject *field_vals[_PY_DATAMODEL_MAX_FIELDS];
    for (int i = 0; i < pos_args; i++) {
        field_vals[i] = args[i];
    }
    for (int i = (int)pos_args; i < n_fields; i++) {
        field_vals[i] = NULL;
    }
    for (Py_ssize_t j = 0; j < nkw; j++) {
        PyObject *k = PyTuple_GET_ITEM(kwnames, j);
        int f_idx = dm_find_field_index(plan, k);
        if (f_idx < 0 || field_vals[f_idx] != NULL) {
            return NULL;
        }
        field_vals[f_idx] = args[pos_args + j];
    }

    PyObject *defs = plan->defaults_tuple;
    int min_args = plan->min_args;
    for (int i = 0; i < n_fields; i++) {
        if (field_vals[i] == NULL) {
            if (i >= min_args && defs != NULL) {
                field_vals[i] = PyTuple_GET_ITEM(defs, i - min_args);
            }
            else {
                return NULL;
            }
        }
    }

    return dm_alloc_and_store_fields(tp, plan, field_vals);
}

static inline int
dm_is_atomic_value(PyObject *v)
{
    return (v == Py_None ||
            PyBool_Check(v) ||
            PyLong_CheckExact(v) ||
            PyFloat_CheckExact(v) ||
            PyUnicode_CheckExact(v) ||
            PyBytes_CheckExact(v) ||
            PyComplex_CheckExact(v));
}

enum {
    _DM_HELPER_NONE = 0,
    _DM_HELPER_DC_ASDICT = 1,
    _DM_HELPER_DC_ASTUPLE = 2,
    _DM_HELPER_DC_REPLACE = 3,
    _DM_HELPER_ATTRS_ASDICT = 4,
    _DM_HELPER_ATTRS_ASTUPLE = 5,
    _DM_HELPER_ATTRS_EVOLVE = 6,
};

static int
dm_classify_helper_func(PyObject *callable)
{
    if (!PyFunction_Check(callable)) {
        return _DM_HELPER_NONE;
    }
    PyFunctionObject *fn = (PyFunctionObject *)callable;
    if (fn->vectorcall != _PyFunction_Vectorcall || fn->func_version == 0 ||
        !PyDict_CheckExact(fn->func_globals))
    {
        return _DM_HELPER_NONE;
    }
    PyCodeObject *co = (PyCodeObject *)fn->func_code;
    PyObject *mod_name = PyDict_GetItemWithError(fn->func_globals, &_Py_ID(__name__));
    if (mod_name == NULL || !PyUnicode_CheckExact(mod_name)) {
        if (PyErr_Occurred()) {
            PyErr_Clear();
        }
        return _DM_HELPER_NONE;
    }
    if (PyUnicode_CompareWithASCIIString(mod_name, "dataclasses") == 0) {
        if (PyUnicode_CompareWithASCIIString(co->co_name, "asdict") == 0 &&
            fn->func_kwdefaults != NULL && PyDict_CheckExact(fn->func_kwdefaults) &&
            PyDict_GetItemString(fn->func_kwdefaults, "dict_factory") == (PyObject *)&PyDict_Type)
        {
            PyObject *inner = PyDict_GetItemString(fn->func_globals, "_asdict_inner");
            PyObject *flds = PyDict_GetItemString(fn->func_globals, "fields");
            if (inner != NULL && PyFunction_Check(inner) &&
                flds != NULL && PyFunction_Check(flds))
            {
                return _DM_HELPER_DC_ASDICT;
            }
        }
        else if (PyUnicode_CompareWithASCIIString(co->co_name, "astuple") == 0 &&
                 fn->func_kwdefaults != NULL && PyDict_CheckExact(fn->func_kwdefaults) &&
                 PyDict_GetItemString(fn->func_kwdefaults, "tuple_factory") == (PyObject *)&PyTuple_Type)
        {
            PyObject *inner = PyDict_GetItemString(fn->func_globals, "_astuple_inner");
            PyObject *flds = PyDict_GetItemString(fn->func_globals, "fields");
            if (inner != NULL && PyFunction_Check(inner) &&
                flds != NULL && PyFunction_Check(flds))
            {
                return _DM_HELPER_DC_ASTUPLE;
            }
        }
        else if (PyUnicode_CompareWithASCIIString(co->co_name, "replace") == 0) {
            PyObject *inner = PyDict_GetItemString(fn->func_globals, "_replace");
            if (inner != NULL && PyFunction_Check(inner)) {
                return _DM_HELPER_DC_REPLACE;
            }
        }
    }
    else if (PyUnicode_CompareWithASCIIString(mod_name, "attr._funcs") == 0) {
        if (PyUnicode_CompareWithASCIIString(co->co_name, "asdict") == 0 &&
            fn->func_defaults != NULL && PyTuple_CheckExact(fn->func_defaults) &&
            PyTuple_GET_SIZE(fn->func_defaults) == 5 &&
            PyTuple_GET_ITEM(fn->func_defaults, 1) == Py_None &&
            PyTuple_GET_ITEM(fn->func_defaults, 2) == (PyObject *)&PyDict_Type &&
            PyTuple_GET_ITEM(fn->func_defaults, 4) == Py_None)
        {
            return _DM_HELPER_ATTRS_ASDICT;
        }
        else if (PyUnicode_CompareWithASCIIString(co->co_name, "astuple") == 0 &&
                 fn->func_defaults != NULL && PyTuple_CheckExact(fn->func_defaults) &&
                 PyTuple_GET_SIZE(fn->func_defaults) == 4 &&
                 PyTuple_GET_ITEM(fn->func_defaults, 1) == Py_None &&
                 PyTuple_GET_ITEM(fn->func_defaults, 2) == (PyObject *)&PyTuple_Type)
        {
            return _DM_HELPER_ATTRS_ASTUPLE;
        }
        else if (PyUnicode_CompareWithASCIIString(co->co_name, "evolve") == 0) {
            return _DM_HELPER_ATTRS_EVOLVE;
        }
    }
    else if (PyUnicode_CompareWithASCIIString(mod_name, "attr._next_gen") == 0) {
        if (PyUnicode_CompareWithASCIIString(co->co_name, "asdict") == 0 &&
            fn->func_kwdefaults != NULL && PyDict_CheckExact(fn->func_kwdefaults) &&
            PyDict_GetItemString(fn->func_kwdefaults, "filter") == Py_None &&
            PyDict_GetItemString(fn->func_kwdefaults, "value_serializer") == Py_None)
        {
            return _DM_HELPER_ATTRS_ASDICT;
        }
        else if (PyUnicode_CompareWithASCIIString(co->co_name, "astuple") == 0 &&
                 fn->func_kwdefaults != NULL && PyDict_CheckExact(fn->func_kwdefaults) &&
                 PyDict_GetItemString(fn->func_kwdefaults, "filter") == Py_None)
        {
            return _DM_HELPER_ATTRS_ASTUPLE;
        }
    }
    else if (PyUnicode_CompareWithASCIIString(mod_name, "attr._make") == 0) {
        if (PyUnicode_CompareWithASCIIString(co->co_name, "evolve") == 0) {
            return _DM_HELPER_ATTRS_EVOLVE;
        }
    }
    return _DM_HELPER_NONE;
}

PyObject *
_PyEval_TryFastDataModelCall(PyObject *callable, PyObject *arg, int *handled)
{
    *handled = 0;
    int kind = dm_classify_helper_func(callable);
    if (kind == _DM_HELPER_NONE) {
        return NULL;
    }
    PyTypeObject *tp = Py_TYPE(arg);
    const _PyDataModelPlan *plan = _PyEval_GetOrCompileDataModelPlan(tp);
    if (plan == NULL || !dm_check_instance_storage(arg, plan)) {
        return NULL;
    }
    if ((kind == _DM_HELPER_DC_ASDICT || kind == _DM_HELPER_DC_ASTUPLE) && !plan->is_dataclass) {
        return NULL;
    }
    if ((kind == _DM_HELPER_ATTRS_ASDICT || kind == _DM_HELPER_ATTRS_ASTUPLE) && !plan->is_attrs) {
        return NULL;
    }

    int n_fields = plan->n_fields;
    PyObject *vals[_PY_DATAMODEL_MAX_FIELDS];
    for (int i = 0; i < n_fields; i++) {
        PyObject *v = *(PyObject **)((char *)arg + plan->field_offsets[i]);
        if (v == NULL || !dm_is_atomic_value(v)) {
            return NULL;
        }
        vals[i] = v;
    }

    *handled = 1;
    if (kind == _DM_HELPER_DC_ASDICT || kind == _DM_HELPER_ATTRS_ASDICT) {
        return _PyDict_FromItems(plan->field_names, 1, vals, 1, n_fields);
    }
    else {
        return PyTuple_FromArray(vals, n_fields);
    }
}

PyObject *
_PyEval_TryFastDataModelKwCall(PyObject *callable, PyObject *const *args, Py_ssize_t total_args,
                               PyObject *kwnames, int *handled)
{
    *handled = 0;
    if (!PyTuple_CheckExact(kwnames)) {
        return NULL;
    }
    Py_ssize_t nkw = PyTuple_GET_SIZE(kwnames);
    Py_ssize_t pos_args = total_args - nkw;
    if (pos_args != 1) {
        return NULL;
    }
    int kind = dm_classify_helper_func(callable);
    if (kind != _DM_HELPER_DC_REPLACE && kind != _DM_HELPER_ATTRS_EVOLVE) {
        return NULL;
    }
    PyObject *inst = args[0];
    PyTypeObject *tp = Py_TYPE(inst);
    const _PyDataModelPlan *plan = _PyEval_GetOrCompileDataModelPlan(tp);
    if (plan == NULL || !plan->init_valid || !dm_check_instance_storage(inst, plan)) {
        return NULL;
    }
    if (kind == _DM_HELPER_DC_REPLACE && !plan->is_dataclass) {
        return NULL;
    }
    if (kind == _DM_HELPER_ATTRS_EVOLVE && !plan->is_attrs) {
        return NULL;
    }
    PyFunctionObject *init_fn = (PyFunctionObject *)plan->init_func;
    if (init_fn->func_version != plan->init_func_version) {
        return NULL;
    }

    int n_fields = plan->n_fields;
    PyObject *field_vals[_PY_DATAMODEL_MAX_FIELDS];
    for (int i = 0; i < n_fields; i++) {
        PyObject *v = *(PyObject **)((char *)inst + plan->field_offsets[i]);
        if (v == NULL) {
            return NULL;
        }
        field_vals[i] = v;
    }
    for (Py_ssize_t j = 0; j < nkw; j++) {
        PyObject *k = PyTuple_GET_ITEM(kwnames, j);
        int f_idx = dm_find_field_index(plan, k);
        if (f_idx < 0) {
            return NULL;
        }
        field_vals[f_idx] = args[1 + j];
    }

    *handled = 1;
    return dm_alloc_and_store_fields(tp, plan, field_vals);
}

int
_PyEval_TryFastObjectSetAttr(PyObject *callable, PyObject *self, PyObject *name, PyObject *value)
{
    if (!_Py_datamodel_opt_enabled || name == NULL || value == NULL || !PyUnicode_CheckExact(name)) {
        return 0;
    }
    if (self == NULL) {
        /* 2-arg call to bound _PyMethodWrapper_Type: _setattr(name, value) */
        if (!Py_IS_TYPE(callable, &_PyMethodWrapper_Type)) {
            return 0;
        }
        _PyMethodWrapperObjectLocal *wp = (_PyMethodWrapperObjectLocal *)callable;
        if (wp->descr == NULL || wp->descr->d_wrapped != (void *)PyObject_GenericSetAttr) {
            return 0;
        }
        self = wp->self;
    }
    else {
        /* 3-arg call to unbound PyWrapperDescr_Type: object.__setattr__(self, name, value) */
        if (!Py_IS_TYPE(callable, &PyWrapperDescr_Type)) {
            return 0;
        }
        PyWrapperDescrObject *wd = (PyWrapperDescrObject *)callable;
        if (wd->d_wrapped != (void *)PyObject_GenericSetAttr) {
            return 0;
        }
    }

    PyTypeObject *tp = Py_TYPE(self);
    const _PyDataModelPlan *plan = _PyEval_GetOrCompileDataModelPlan(tp);
    if (plan == NULL) {
        return 0;
    }
    int f_idx = dm_find_field_index(plan, name);
    if (f_idx < 0) {
        return 0;
    }
    if (plan->storage_kind == _PY_DATAMODEL_STORAGE_SLOT) {
        PyObject **slot = (PyObject **)((char *)self + plan->field_offsets[f_idx]);
        PyObject *old = *slot;
        *slot = Py_NewRef(value);
        Py_XDECREF(old);
        return 1;
    }
    else if (plan->storage_kind == _PY_DATAMODEL_STORAGE_INLINE) {
        if (_PyObject_GetManagedDict(self) != NULL) {
            return 0;
        }
        PyDictValues *vals = _PyObject_InlineValues(self);
        if (!FT_ATOMIC_LOAD_UINT8(vals->valid)) {
            return 0;
        }
        PyObject **slot = (PyObject **)((char *)self + plan->field_offsets[f_idx]);
        PyObject *old = *slot;
        *slot = Py_NewRef(value);
        if (old == NULL) {
            _PyDictValues_AddToInsertionOrder(vals, plan->field_inline_idx[f_idx]);
        }
        else {
            Py_DECREF(old);
        }
        return 1;
    }
    return 0;
}
