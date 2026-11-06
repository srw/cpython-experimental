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
        if (!bound_method && _PyEval_IsMpmathFastCall((PyObject *)func)) {
            opcode = CALL_PY_GENERAL;
        }
        else if (_PyEval_IsJinjaFastCall((PyObject *)func)) {
            opcode = bound_method ? CALL_BOUND_METHOD_GENERAL : CALL_PY_GENERAL;
        }
        else {
            opcode =
                bound_method ? CALL_BOUND_METHOD_EXACT_ARGS : CALL_PY_EXACT_ARGS;
        }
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

static _PyBinaryOpSpecializationDescr _Py_MpmathBinOp_Descr = {
    .oparg = 0,
    .lhs_type = NULL,
    .rhs_type = NULL,
    .guard = binop_inline_math_guard_fallback,
    .action = binop_inline_math_action_fallback,
    .result_type = NULL,
    .result_unique = 4,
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
                    else if (_PyEval_MpmathBinOpGuard(lhs, rhs, NB_SUBSCR)) {
                        specialize(instr, BINARY_OP_EXTEND);
                        write_ptr(cache->external_cache, (void *)&_Py_MpmathBinOp_Descr);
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

    if (_PyEval_MpmathBinOpGuard(lhs, rhs, oparg)) {
        specialize(instr, BINARY_OP_EXTEND);
        write_ptr(cache->external_cache, (void *)&_Py_MpmathBinOp_Descr);
        return;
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

/* =========================================================================
 * Ecosystem #3: Arbitrary-Precision Floating-Point & Special Functions
 * (mpmath 1.3.0) C-Level Fast Paths
 * ========================================================================= */

int _Py_mpmath_opt_enabled = 1;

typedef unsigned __int128 mp_u128;
typedef __int128 mp_i128;

/* Parsed raw 4-tuple (sign, man, exp, bc) representation.
 * Special values when man is zero (is_zero_man == 1):
 *   exp == 0:    fzero  (0, 0, 0, 0)
 *   exp == -123: finf   (0, 0, -123, -2)
 *   exp == -456: fninf  (1, 0, -456, -3)
 *   exp == -789: fnan   (0, 0, -789, -1)
 */
typedef struct {
    int sign;           /* 0 or 1 */
    int is_zero_man;    /* 1 if man == 0, 0 if man > 0 */
    int fits_u128;      /* 1 if man fits in mp_u128 */
    mp_u128 man_u128;   /* valid when fits_u128 == 1 */
    PyObject *man_obj;  /* borrowed PyLongObject* */
    Py_ssize_t exp;
    Py_ssize_t bc;
    PyObject *raw_tuple; /* borrowed original 4-tuple */
} _PyMpmathRaw;

static PyObject *mp_str_mpf_slot = NULL;
static PyObject *mp_str_ctxdata = NULL;
static PyObject *mp_str_data = NULL;
static PyObject *mp_str_rows = NULL;
static PyObject *mp_str_cols = NULL;
static PyObject *mp_str_LU = NULL;
static PyObject *mp_str_ctx = NULL;
static PyObject *mp_str_zero = NULL;
static PyObject *mp_str_mpf = NULL;

static PyObject *mp_cached_fzero = NULL;
static PyObject *mp_cached_fone = NULL;
static PyObject *mp_cached_finf = NULL;
static PyObject *mp_cached_fninf = NULL;
static PyObject *mp_cached_fnan = NULL;

static inline PyObject *
mpmath_small_int(int val)
{
    return (PyObject *)&_Py_SINGLETON(small_ints)[_PY_NSMALLNEGINTS + val];
}
#define _PyLong_GetSmallInt_internal(v) mpmath_small_int(v)

static inline int
mpmath_ensure_strings(void)
{
    if (__builtin_expect(mp_str_mpf_slot != NULL, 1)) {
        return 1;
    }
    mp_str_mpf_slot = PyUnicode_InternFromString("_mpf_");
    mp_str_ctxdata = PyUnicode_InternFromString("_ctxdata");
    mp_str_data = PyUnicode_InternFromString("_matrix__data");
    mp_str_rows = PyUnicode_InternFromString("_matrix__rows");
    mp_str_cols = PyUnicode_InternFromString("_matrix__cols");
    mp_str_LU = PyUnicode_InternFromString("_LU");
    mp_str_ctx = PyUnicode_InternFromString("ctx");
    mp_str_zero = PyUnicode_InternFromString("zero");
    mp_str_mpf = PyUnicode_InternFromString("mpf");
    if (!mp_str_mpf_slot || !mp_str_ctxdata || !mp_str_data ||
        !mp_str_rows || !mp_str_cols || !mp_str_LU ||
        !mp_str_ctx || !mp_str_zero || !mp_str_mpf)
    {
        PyErr_Clear();
        return 0;
    }
    return 1;
}

static PyObject *
mpmath_make_4tuple_ssizet(int sign, PyObject *man_steal, Py_ssize_t exp, Py_ssize_t bc)
{
    if (man_steal == NULL) {
        return NULL;
    }
    PyObject *s_o = _PyLong_GetSmallInt_internal(sign ? 1 : 0);
    PyObject *e_o = PyLong_FromSsize_t(exp);
    PyObject *b_o = PyLong_FromSsize_t(bc);
    if (e_o == NULL || b_o == NULL) {
        Py_DECREF(man_steal);
        Py_XDECREF(e_o);
        Py_XDECREF(b_o);
        return NULL;
    }
    PyObject *tup = PyTuple_New(4);
    if (tup == NULL) {
        Py_DECREF(man_steal);
        Py_DECREF(e_o);
        Py_DECREF(b_o);
        return NULL;
    }
    PyTuple_SET_ITEM(tup, 0, Py_NewRef(s_o));
    PyTuple_SET_ITEM(tup, 1, man_steal);
    PyTuple_SET_ITEM(tup, 2, e_o);
    PyTuple_SET_ITEM(tup, 3, b_o);
    return tup;
}

static inline PyObject *
mpmath_get_special_tuple(int which)
{
    /* which: 0=fzero, 1=fone, 2=finf, 3=fninf, 4=fnan */
    if (__builtin_expect(mp_cached_fzero == NULL, 0)) {
        mp_cached_fzero = mpmath_make_4tuple_ssizet(0, PyLong_FromLong(0), 0, 0);
        mp_cached_fone  = mpmath_make_4tuple_ssizet(0, PyLong_FromLong(1), 0, 1);
        mp_cached_finf  = mpmath_make_4tuple_ssizet(0, PyLong_FromLong(0), -456, -2);
        mp_cached_fninf = mpmath_make_4tuple_ssizet(1, PyLong_FromLong(0), -789, -3);
        mp_cached_fnan  = mpmath_make_4tuple_ssizet(0, PyLong_FromLong(0), -123, -1);
    }
    switch (which) {
        case 0: return Py_XNewRef(mp_cached_fzero);
        case 1: return Py_XNewRef(mp_cached_fone);
        case 2: return Py_XNewRef(mp_cached_finf);
        case 3: return Py_XNewRef(mp_cached_fninf);
        default: return Py_XNewRef(mp_cached_fnan);
    }
}

static inline int
mpmath_bitcount_u64(uint64_t v)
{
    return v == 0 ? 0 : (64 - __builtin_clzll(v));
}

static inline int
mpmath_bitcount_u128(mp_u128 v)
{
    uint64_t hi = (uint64_t)(v >> 64);
    if (hi != 0) {
        return 128 - __builtin_clzll(hi);
    }
    uint64_t lo = (uint64_t)v;
    return lo == 0 ? 0 : (64 - __builtin_clzll(lo));
}

static inline int
mpmath_ctz_u128(mp_u128 v)
{
    uint64_t lo = (uint64_t)v;
    if (lo != 0) {
        return __builtin_ctzll(lo);
    }
    uint64_t hi = (uint64_t)(v >> 64);
    return 64 + __builtin_ctzll(hi);
}

static inline Py_ssize_t
mpmath_bitcount_pylong(PyObject *n_obj)
{
    if (!PyLong_Check(n_obj)) {
        return -1;
    }
    PyLongObject *v = (PyLongObject *)n_obj;
    if (_PyLong_IsZero(v)) {
        return 0;
    }
    if (_PyLong_IsCompact(v)) {
        Py_ssize_t val = _PyLong_CompactValue(v);
        uint64_t uval = val < 0 ? (uint64_t)(-(val + 1)) + 1ULL : (uint64_t)val;
        return mpmath_bitcount_u64(uval);
    }
    Py_ssize_t ndigits = _PyLong_DigitCount(v);
    digit top = v->long_value.ob_digit[ndigits - 1];
    return (ndigits - 1) * PyLong_SHIFT + mpmath_bitcount_u64((uint64_t)top);
}

static inline int
mpmath_pylong_to_u128(PyObject *obj, int *out_sign, mp_u128 *out_val)
{
    if (!PyLong_Check(obj)) {
        return 0;
    }
    PyLongObject *v = (PyLongObject *)obj;
    if (_PyLong_IsZero(v)) {
        *out_sign = 0;
        *out_val = 0;
        return 1;
    }
    if (_PyLong_IsCompact(v)) {
        Py_ssize_t sval = _PyLong_CompactValue(v);
        if (sval < 0) {
            *out_sign = 1;
            *out_val = (mp_u128)((uint64_t)(-(sval + 1)) + 1ULL);
        }
        else {
            *out_sign = 0;
            *out_val = (mp_u128)(uint64_t)sval;
        }
        return 1;
    }
    Py_ssize_t ndigits = _PyLong_DigitCount(v);
    *out_sign = _PyLong_IsNegative(v) ? 1 : 0;
    if (ndigits * PyLong_SHIFT <= 120) {
        mp_u128 acc = 0;
        for (Py_ssize_t i = ndigits - 1; i >= 0; i--) {
            acc = (acc << PyLong_SHIFT) | (mp_u128)v->long_value.ob_digit[i];
        }
        *out_val = acc;
        return 1;
    }
    if (ndigits == 5 && PyLong_SHIFT == 30) {
        digit d4 = v->long_value.ob_digit[4];
        if (d4 < (1U << 8)) {
            mp_u128 acc = (mp_u128)d4;
            for (Py_ssize_t i = 3; i >= 0; i--) {
                acc = (acc << 30) | (mp_u128)v->long_value.ob_digit[i];
            }
            *out_val = acc;
            return 1;
        }
    }
    return 0;
}

static PyObject *
mpmath_pylong_from_u128(mp_u128 val, int is_neg)
{
    if ((val >> 64) == 0) {
        uint64_t lo = (uint64_t)val;
        if (!is_neg && lo <= (uint64_t)PY_SSIZE_T_MAX) {
            return PyLong_FromSsize_t((Py_ssize_t)lo);
        }
        if (is_neg && lo <= (uint64_t)PY_SSIZE_T_MAX) {
            return PyLong_FromSsize_t(-(Py_ssize_t)lo);
        }
    }
    /* Construct multi-digit PyLong directly in base 2^PyLong_SHIFT */
    digit digits[6];
    int ndigits = 0;
    mp_u128 tmp = val;
    while (tmp != 0) {
        digits[ndigits++] = (digit)(tmp & PyLong_MASK);
        tmp >>= PyLong_SHIFT;
    }
_Py_COMP_DIAG_PUSH
_Py_COMP_DIAG_IGNORE_DEPR_DECLS
    PyLongObject *res = _PyLong_New(ndigits);
_Py_COMP_DIAG_POP
    if (res == NULL) {
        return NULL;
    }
    for (int i = 0; i < ndigits; i++) {
        res->long_value.ob_digit[i] = digits[i];
    }
    _PyLong_SetSignAndDigitCount(res, is_neg ? -1 : 1, ndigits);
    return (PyObject *)res;
}

static inline int
mpmath_parse_rnd(PyObject *rnd_obj)
{
    if (rnd_obj == NULL || !PyUnicode_Check(rnd_obj)) {
        return 0;
    }
    if (PyUnicode_GET_LENGTH(rnd_obj) != 1) {
        return 0;
    }
    Py_UCS4 ch = PyUnicode_READ_CHAR(rnd_obj, 0);
    if (ch == 'n' || ch == 'f' || ch == 'c' || ch == 'd' || ch == 'u') {
        return (int)ch;
    }
    return 0;
}

static inline int
mpmath_shifts_down(int rnd, int sign)
{
    switch (rnd) {
        case 'f': return sign == 0;
        case 'c': return sign != 0;
        case 'd': return 1;
        case 'u': return 0;
        default:  return 1;
    }
}

/* Inspect bit `bit_idx` of a positive PyLongObject */
static inline int
mpmath_pylong_get_bit(PyLongObject *v, Py_ssize_t bit_idx)
{
    Py_ssize_t d_idx = bit_idx / PyLong_SHIFT;
    Py_ssize_t ndigits = _PyLong_DigitCount(v);
    if (d_idx < 0 || d_idx >= ndigits) {
        return 0;
    }
    int shift = (int)(bit_idx % PyLong_SHIFT);
    return (int)((v->long_value.ob_digit[d_idx] >> shift) & 1);
}

/* Check whether any of bits [0, k-1] of positive PyLongObject `v` is non-zero */
static inline int
mpmath_pylong_has_nonzero_low_bits(PyLongObject *v, Py_ssize_t k)
{
    if (k <= 0) {
        return 0;
    }
    Py_ssize_t ndigits = _PyLong_DigitCount(v);
    Py_ssize_t full_digits = k / PyLong_SHIFT;
    int rem_bits = (int)(k % PyLong_SHIFT);
    if (full_digits >= ndigits) {
        return !_PyLong_IsZero(v);
    }
    for (Py_ssize_t i = 0; i < full_digits; i++) {
        if (v->long_value.ob_digit[i] != 0) {
            return 1;
        }
    }
    if (rem_bits > 0) {
        digit mask = ((digit)1 << rem_bits) - 1;
        if ((v->long_value.ob_digit[full_digits] & mask) != 0) {
            return 1;
        }
    }
    return 0;
}

/* Count trailing zero bits of a positive PyLongObject `v` */
static inline Py_ssize_t
mpmath_pylong_ctz(PyLongObject *v)
{
    Py_ssize_t ndigits = _PyLong_DigitCount(v);
    for (Py_ssize_t i = 0; i < ndigits; i++) {
        digit d = v->long_value.ob_digit[i];
        if (d != 0) {
            return i * PyLong_SHIFT + __builtin_ctzll((uint64_t)d);
        }
    }
    return 0;
}

/* Core C implementation of _normalize and _normalize1 on mp_u128 */
static PyObject *
mpmath_normalize_u128(int sign, mp_u128 man, Py_ssize_t exp, Py_ssize_t bc,
                      Py_ssize_t prec, int rnd)
{
    if (man == 0) {
        return mpmath_get_special_tuple(0);
    }
    Py_ssize_t n = bc - prec;
    if (n > 0) {
        if (n >= 128) {
            /* Shifting right by >= 128 bits when man < 2^128 */
            int inc = 0;
            if (rnd == 'n') {
                if (n == 128) {
                    int bit_n_1 = (int)(man >> 127);
                    int has_low = (man & (((mp_u128)1 << 127) - 1)) != 0;
                    if (bit_n_1 && has_low) {
                        inc = 1;
                    }
                }
            }
            else if (!mpmath_shifts_down(rnd, sign)) {
                inc = 1;
            }
            man = (mp_u128)inc;
        }
        else {
            int inc = 0;
            if (rnd == 'n') {
                mp_u128 t = man >> (n - 1);
                if (t & 1) {
                    int sticky = (n > 1) && ((man & (((mp_u128)1 << (n - 1)) - 1)) != 0);
                    if ((t & 2) || sticky) {
                        inc = 1;
                    }
                }
            }
            else if (!mpmath_shifts_down(rnd, sign)) {
                if ((man & (((mp_u128)1 << n) - 1)) != 0) {
                    inc = 1;
                }
            }
            man = (man >> n) + (mp_u128)inc;
        }
        exp += n;
        bc = prec;
    }
    if ((man & 1) == 0) {
        int tz = mpmath_ctz_u128(man);
        man >>= tz;
        exp += tz;
        bc -= tz;
    }
    if (man == 1) {
        bc = 1;
    }
    PyObject *man_o = mpmath_pylong_from_u128(man, 0);
    return mpmath_make_4tuple_ssizet(sign, man_o, exp, bc);
}

/* Core C implementation of _normalize and _normalize1 for arbitrary PyLong */
static PyObject *
mpmath_normalize_pylong(int sign, PyObject *man_in, Py_ssize_t exp, Py_ssize_t bc,
                        Py_ssize_t prec, int rnd, int man_is_odd)
{
    int m_sign = 0;
    mp_u128 m_u128 = 0;
    if (bc <= 126 && mpmath_pylong_to_u128(man_in, &m_sign, &m_u128) && m_sign == 0) {
        return mpmath_normalize_u128(sign, m_u128, exp, bc, prec, rnd);
    }
    PyLongObject *v = (PyLongObject *)man_in;
    if (_PyLong_IsZero(v)) {
        return mpmath_get_special_tuple(0);
    }
    if (man_is_odd && bc <= prec) {
        return mpmath_make_4tuple_ssizet(sign, Py_NewRef(man_in), exp, bc);
    }
    PyObject *man = Py_NewRef(man_in);
    Py_ssize_t n = bc - prec;
    if (n > 0) {
        int inc = 0;
        PyLongObject *lv = (PyLongObject *)man;
        if (rnd == 'n') {
            int bit_nm1 = mpmath_pylong_get_bit(lv, n - 1);
            if (bit_nm1) {
                int bit_n = mpmath_pylong_get_bit(lv, n);
                if (bit_n || mpmath_pylong_has_nonzero_low_bits(lv, n - 1)) {
                    inc = 1;
                }
            }
        }
        else if (!mpmath_shifts_down(rnd, sign)) {
            if (mpmath_pylong_has_nonzero_low_bits(lv, n)) {
                inc = 1;
            }
        }
        PyObject *n_obj = PyLong_FromSsize_t(n);
        if (n_obj == NULL) {
            Py_DECREF(man);
            return NULL;
        }
        PyObject *shifted = PyNumber_Rshift(man, n_obj);
        Py_DECREF(n_obj);
        Py_DECREF(man);
        if (shifted == NULL) {
            return NULL;
        }
        man = shifted;
        if (inc) {
            PyObject *one = _PyLong_GetSmallInt_internal(1);
            PyObject *inc_man = PyNumber_Add(man, one);
            Py_DECREF(man);
            if (inc_man == NULL) {
                return NULL;
            }
            man = inc_man;
        }
        exp += n;
        bc = prec;
    }
    PyLongObject *lv2 = (PyLongObject *)man;
    if (!_PyLong_IsZero(lv2) && (lv2->long_value.ob_digit[0] & 1) == 0) {
        Py_ssize_t tz = mpmath_pylong_ctz(lv2);
        if (tz > 0) {
            PyObject *tz_obj = PyLong_FromSsize_t(tz);
            if (tz_obj == NULL) {
                Py_DECREF(man);
                return NULL;
            }
            PyObject *stripped = PyNumber_Rshift(man, tz_obj);
            Py_DECREF(tz_obj);
            Py_DECREF(man);
            if (stripped == NULL) {
                return NULL;
            }
            man = stripped;
            exp += tz;
            bc -= tz;
        }
    }
    if (_PyLong_IsCompact((PyLongObject *)man) &&
        _PyLong_CompactValue((PyLongObject *)man) == 1)
    {
        bc = 1;
    }
    return mpmath_make_4tuple_ssizet(sign, man, exp, bc);
}

static PyObject *
mpmath_c_from_man_exp(PyObject *man_obj, Py_ssize_t exp, Py_ssize_t prec, int rnd)
{
    int sign = 0;
    mp_u128 uval = 0;
    if (mpmath_pylong_to_u128(man_obj, &sign, &uval)) {
        if (uval == 0) {
            return mpmath_get_special_tuple(0);
        }
        int bc = mpmath_bitcount_u128(uval);
        if (prec <= 0) {
            if ((uval & 1) == 0) {
                int tz = mpmath_ctz_u128(uval);
                uval >>= tz;
                exp += tz;
                bc -= tz;
            }
            PyObject *m_o = mpmath_pylong_from_u128(uval, 0);
            return mpmath_make_4tuple_ssizet(sign, m_o, exp, bc);
        }
        return mpmath_normalize_u128(sign, uval, exp, bc, prec, rnd);
    }
    if (!PyLong_Check(man_obj)) {
        return NULL;
    }
    PyLongObject *lv = (PyLongObject *)man_obj;
    if (_PyLong_IsZero(lv)) {
        return mpmath_get_special_tuple(0);
    }
    PyObject *abs_man = NULL;
    if (_PyLong_IsNegative(lv)) {
        sign = 1;
        abs_man = PyNumber_Negative(man_obj);
        if (abs_man == NULL) {
            return NULL;
        }
    }
    else {
        abs_man = Py_NewRef(man_obj);
    }
    Py_ssize_t bc = mpmath_bitcount_pylong(abs_man);
    if (prec <= 0) {
        PyLongObject *alv = (PyLongObject *)abs_man;
        if ((alv->long_value.ob_digit[0] & 1) == 0) {
            Py_ssize_t tz = mpmath_pylong_ctz(alv);
            if (tz > 0) {
                PyObject *tz_obj = PyLong_FromSsize_t(tz);
                if (tz_obj == NULL) {
                    Py_DECREF(abs_man);
                    return NULL;
                }
                PyObject *stripped = PyNumber_Rshift(abs_man, tz_obj);
                Py_DECREF(tz_obj);
                Py_DECREF(abs_man);
                if (stripped == NULL) {
                    return NULL;
                }
                abs_man = stripped;
                exp += tz;
                bc -= tz;
            }
        }
        return mpmath_make_4tuple_ssizet(sign, abs_man, exp, bc);
    }
    PyObject *res = mpmath_normalize_pylong(sign, abs_man, exp, bc, prec, rnd, 0);
    Py_DECREF(abs_man);
    return res;
}

static PyObject *
mpmath_c_from_float(double x, Py_ssize_t prec, int rnd)
{
    if (isnan(x)) {
        return mpmath_get_special_tuple(4); /* fnan */
    }
    if (isinf(x)) {
        return mpmath_get_special_tuple(x > 0.0 ? 2 : 3); /* finf : fninf */
    }
    if (x == 0.0) {
        return mpmath_get_special_tuple(0); /* fzero */
    }
    int e = 0;
    double m = frexp(x, &e);
    int sign = 0;
    if (m < 0.0) {
        sign = 1;
        m = -m;
    }
    uint64_t man64 = (uint64_t)(m * (double)(1ULL << 53));
    Py_ssize_t exp = (Py_ssize_t)e - 53;
    int bc = mpmath_bitcount_u64(man64);
    if (prec <= 0) {
        if ((man64 & 1) == 0) {
            int tz = __builtin_ctzll(man64);
            man64 >>= tz;
            exp += tz;
            bc -= tz;
        }
        return mpmath_make_4tuple_ssizet(sign, PyLong_FromUnsignedLongLong(man64), exp, bc);
    }
    return mpmath_normalize_u128(sign, (mp_u128)man64, exp, bc, prec, rnd);
}

static inline int
mpmath_unpack_raw(PyObject *tup, _PyMpmathRaw *out)
{
    if (!PyTuple_CheckExact(tup) || PyTuple_GET_SIZE(tup) != 4) {
        return 0;
    }
    PyObject *s_o = PyTuple_GET_ITEM(tup, 0);
    PyObject *m_o = PyTuple_GET_ITEM(tup, 1);
    PyObject *e_o = PyTuple_GET_ITEM(tup, 2);
    PyObject *b_o = PyTuple_GET_ITEM(tup, 3);
    if (!PyLong_Check(s_o) || !PyLong_Check(m_o) ||
        !PyLong_Check(e_o) || !PyLong_Check(b_o))
    {
        return 0;
    }
    if (!_PyLong_IsCompact((PyLongObject *)s_o) ||
        !_PyLong_IsCompact((PyLongObject *)e_o) ||
        !_PyLong_IsCompact((PyLongObject *)b_o))
    {
        return 0;
    }
    Py_ssize_t s_val = _PyLong_CompactValue((PyLongObject *)s_o);
    if (s_val != 0 && s_val != 1) {
        return 0;
    }
    out->sign = (int)s_val;
    out->man_obj = m_o;
    out->exp = _PyLong_CompactValue((PyLongObject *)e_o);
    out->bc = _PyLong_CompactValue((PyLongObject *)b_o);
    out->raw_tuple = tup;
    if (_PyLong_IsZero((PyLongObject *)m_o)) {
        out->is_zero_man = 1;
        out->fits_u128 = 1;
        out->man_u128 = 0;
        return 1;
    }
    if (_PyLong_IsNegative((PyLongObject *)m_o)) {
        return 0;
    }
    out->is_zero_man = 0;
    int m_sign = 0;
    if (out->bc <= 126 && mpmath_pylong_to_u128(m_o, &m_sign, &out->man_u128) && m_sign == 0) {
        out->fits_u128 = 1;
    }
    else {
        out->fits_u128 = 0;
        out->man_u128 = 0;
    }
    return 1;
}

static inline int
mpmath_raw_sign(const _PyMpmathRaw *r)
{
    if (r->is_zero_man) {
        if (r->exp == -456 && r->bc == -2 && r->sign == 0) {
            return 1;  /* finf */
        }
        if (r->exp == -789 && r->bc == -3 && r->sign == 1) {
            return -1; /* fninf */
        }
        return 0;      /* fzero or fnan */
    }
    return r->sign ? -1 : 1;
}

static inline int
mpmath_raw_is_nan(const _PyMpmathRaw *r)
{
    return r->is_zero_man && r->exp == -123 && r->bc == -1;
}

static inline int
mpmath_raw_is_zero(const _PyMpmathRaw *r)
{
    return r->is_zero_man && r->exp == 0 && r->bc == 0 && r->sign == 0;
}

static inline int
mpmath_raw_is_inf(const _PyMpmathRaw *r)
{
    return r->is_zero_man && r->exp == -456 && r->bc == -2 && r->sign == 0;
}

static inline int
mpmath_raw_is_ninf(const _PyMpmathRaw *r)
{
    return r->is_zero_man && r->exp == -789 && r->bc == -3 && r->sign == 1;
}

static inline int
mpmath_raw_equal_exact(const _PyMpmathRaw *s, const _PyMpmathRaw *t)
{
    if (s->sign != t->sign || s->exp != t->exp || s->bc != t->bc ||
        s->is_zero_man != t->is_zero_man)
    {
        return 0;
    }
    if (s->is_zero_man) {
        return 1;
    }
    if (s->fits_u128 && t->fits_u128) {
        return s->man_u128 == t->man_u128;
    }
    int cmp = PyObject_RichCompareBool(s->man_obj, t->man_obj, Py_EQ);
    if (cmp < 0) {
        PyErr_Clear();
        return 0;
    }
    return cmp;
}

static PyObject *
mpmath_c_mpf_neg(const _PyMpmathRaw *s, Py_ssize_t prec, int rnd)
{
    if (s->is_zero_man) {
        if (s->exp != 0) {
            if (mpmath_raw_is_inf(s)) {
                return mpmath_get_special_tuple(3); /* fninf */
            }
            if (mpmath_raw_is_ninf(s)) {
                return mpmath_get_special_tuple(2); /* finf */
            }
        }
        return Py_NewRef(s->raw_tuple);
    }
    if (prec <= 0) {
        return mpmath_make_4tuple_ssizet(1 - s->sign, Py_NewRef(s->man_obj), s->exp, s->bc);
    }
    if (s->fits_u128 && s->bc <= prec && (s->man_u128 & 1)) {
        return mpmath_make_4tuple_ssizet(1 - s->sign, Py_NewRef(s->man_obj), s->exp, s->bc);
    }
    return mpmath_normalize_pylong(1 - s->sign, s->man_obj, s->exp, s->bc, prec, rnd, 1);
}

static PyObject *
mpmath_c_mpf_pos(const _PyMpmathRaw *s, Py_ssize_t prec, int rnd)
{
    if (prec > 0) {
        if (s->is_zero_man && s->exp != 0) {
            return Py_NewRef(s->raw_tuple);
        }
        if (s->is_zero_man) {
            return mpmath_get_special_tuple(0);
        }
        if (s->bc <= prec && s->fits_u128 && (s->man_u128 & 1)) {
            return Py_NewRef(s->raw_tuple);
        }
        return mpmath_normalize_pylong(s->sign, s->man_obj, s->exp, s->bc, prec, rnd, 1);
    }
    return Py_NewRef(s->raw_tuple);
}

static PyObject *
mpmath_c_mpf_abs(const _PyMpmathRaw *s, Py_ssize_t prec, int rnd)
{
    if (s->is_zero_man && s->exp != 0) {
        if (mpmath_raw_is_ninf(s)) {
            return mpmath_get_special_tuple(2); /* finf */
        }
        return Py_NewRef(s->raw_tuple);
    }
    if (prec <= 0) {
        if (s->sign) {
            return mpmath_make_4tuple_ssizet(0, Py_NewRef(s->man_obj), s->exp, s->bc);
        }
        return Py_NewRef(s->raw_tuple);
    }
    if (s->is_zero_man) {
        return mpmath_get_special_tuple(0);
    }
    if (s->bc <= prec && s->fits_u128 && (s->man_u128 & 1)) {
        if (s->sign == 0) {
            return Py_NewRef(s->raw_tuple);
        }
        return mpmath_make_4tuple_ssizet(0, Py_NewRef(s->man_obj), s->exp, s->bc);
    }
    return mpmath_normalize_pylong(0, s->man_obj, s->exp, s->bc, prec, rnd, 1);
}

static PyObject *
mpmath_c_mpf_add(const _PyMpmathRaw *s_in, const _PyMpmathRaw *t_in,
                 Py_ssize_t prec, int rnd, int is_sub)
{
    _PyMpmathRaw s = *s_in;
    _PyMpmathRaw t = *t_in;
    t.sign ^= (is_sub ? 1 : 0);

    if (!s.is_zero_man && !t.is_zero_man) {
        Py_ssize_t offset = s.exp - t.exp;
        if (offset == 0) {
            if (s.fits_u128 && t.fits_u128 && s.bc <= 126 && t.bc <= 126) {
                mp_u128 man;
                int rsign = s.sign;
                if (s.sign == t.sign) {
                    man = s.man_u128 + t.man_u128;
                }
                else {
                    if (s.man_u128 >= t.man_u128) {
                        man = s.man_u128 - t.man_u128;
                    }
                    else {
                        man = t.man_u128 - s.man_u128;
                        rsign = t.sign;
                    }
                }
                int bc = mpmath_bitcount_u128(man);
                return mpmath_normalize_u128(rsign, man, t.exp, bc, prec ? prec : bc, rnd);
            }
            PyObject *man_o = NULL;
            int rsign = s.sign;
            if (s.sign == t.sign) {
                man_o = PyNumber_Add(t.man_obj, s.man_obj);
            }
            else {
                int cmp = PyObject_RichCompareBool(s.man_obj, t.man_obj, Py_GE);
                if (cmp < 0) {
                    return NULL;
                }
                if (cmp) {
                    man_o = PyNumber_Subtract(s.man_obj, t.man_obj);
                    rsign = s.sign;
                }
                else {
                    man_o = PyNumber_Subtract(t.man_obj, s.man_obj);
                    rsign = t.sign;
                }
            }
            if (man_o == NULL) {
                return NULL;
            }
            Py_ssize_t bc = mpmath_bitcount_pylong(man_o);
            PyObject *res = mpmath_normalize_pylong(rsign, man_o, t.exp, bc, prec ? prec : bc, rnd, 0);
            Py_DECREF(man_o);
            return res;
        }
        else if (offset > 0) {
            if (offset > 100 && prec > 0) {
                Py_ssize_t delta = s.bc + s.exp - t.bc - t.exp;
                if (delta > prec + 4) {
                    offset = prec + 4;
                    if (s.fits_u128 && s.bc + offset <= 126) {
                        mp_u128 sman = s.man_u128 << offset;
                        if (t.sign == s.sign) {
                            sman += 1;
                        }
                        else {
                            sman -= 1;
                        }
                        int bc = mpmath_bitcount_u128(sman);
                        return mpmath_normalize_u128(s.sign, sman, s.exp - offset, bc, prec, rnd);
                    }
                    PyObject *off_o = PyLong_FromSsize_t(offset);
                    if (off_o == NULL) {
                        return NULL;
                    }
                    PyObject *sh = PyNumber_Lshift(s.man_obj, off_o);
                    Py_DECREF(off_o);
                    if (sh == NULL) {
                        return NULL;
                    }
                    PyObject *one = _PyLong_GetSmallInt_internal(1);
                    PyObject *sman = (t.sign == s.sign)
                        ? PyNumber_Add(sh, one)
                        : PyNumber_Subtract(sh, one);
                    Py_DECREF(sh);
                    if (sman == NULL) {
                        return NULL;
                    }
                    Py_ssize_t bc = mpmath_bitcount_pylong(sman);
                    PyObject *res = mpmath_normalize_pylong(s.sign, sman, s.exp - offset, bc, prec, rnd, 1);
                    Py_DECREF(sman);
                    return res;
                }
            }
            if (s.fits_u128 && t.fits_u128 && s.bc + offset <= 126 && t.bc <= 126) {
                mp_u128 sh_s = s.man_u128 << offset;
                mp_u128 man;
                int rsign = s.sign;
                if (s.sign == t.sign) {
                    man = t.man_u128 + sh_s;
                }
                else {
                    if (sh_s >= t.man_u128) {
                        man = sh_s - t.man_u128;
                        rsign = s.sign;
                    }
                    else {
                        man = t.man_u128 - sh_s;
                        rsign = t.sign;
                    }
                }
                int bc = mpmath_bitcount_u128(man);
                return mpmath_normalize_u128(rsign, man, t.exp, bc, prec ? prec : bc, rnd);
            }
            PyObject *off_o = PyLong_FromSsize_t(offset);
            if (off_o == NULL) {
                return NULL;
            }
            PyObject *sh_s = PyNumber_Lshift(s.man_obj, off_o);
            Py_DECREF(off_o);
            if (sh_s == NULL) {
                return NULL;
            }
            PyObject *man_o = NULL;
            int rsign = s.sign;
            if (s.sign == t.sign) {
                man_o = PyNumber_Add(t.man_obj, sh_s);
            }
            else {
                int cmp = PyObject_RichCompareBool(sh_s, t.man_obj, Py_GE);
                if (cmp < 0) {
                    Py_DECREF(sh_s);
                    return NULL;
                }
                if (cmp) {
                    man_o = PyNumber_Subtract(sh_s, t.man_obj);
                    rsign = s.sign;
                }
                else {
                    man_o = PyNumber_Subtract(t.man_obj, sh_s);
                    rsign = t.sign;
                }
            }
            Py_DECREF(sh_s);
            if (man_o == NULL) {
                return NULL;
            }
            Py_ssize_t bc = mpmath_bitcount_pylong(man_o);
            PyObject *res = mpmath_normalize_pylong(rsign, man_o, t.exp, bc, prec ? prec : bc, rnd, 1);
            Py_DECREF(man_o);
            return res;
        }
        else {
            /* offset < 0 */
            Py_ssize_t neg_offset = -offset;
            if (offset < -100 && prec > 0) {
                Py_ssize_t delta = t.bc + t.exp - s.bc - s.exp;
                if (delta > prec + 4) {
                    Py_ssize_t p_off = prec + 4;
                    if (t.fits_u128 && t.bc + p_off <= 126) {
                        mp_u128 tman = t.man_u128 << p_off;
                        if (s.sign == t.sign) {
                            tman += 1;
                        }
                        else {
                            tman -= 1;
                        }
                        int bc = mpmath_bitcount_u128(tman);
                        return mpmath_normalize_u128(t.sign, tman, t.exp - p_off, bc, prec, rnd);
                    }
                    PyObject *off_o = PyLong_FromSsize_t(p_off);
                    if (off_o == NULL) {
                        return NULL;
                    }
                    PyObject *sh = PyNumber_Lshift(t.man_obj, off_o);
                    Py_DECREF(off_o);
                    if (sh == NULL) {
                        return NULL;
                    }
                    PyObject *one = _PyLong_GetSmallInt_internal(1);
                    PyObject *tman = (s.sign == t.sign)
                        ? PyNumber_Add(sh, one)
                        : PyNumber_Subtract(sh, one);
                    Py_DECREF(sh);
                    if (tman == NULL) {
                        return NULL;
                    }
                    Py_ssize_t bc = mpmath_bitcount_pylong(tman);
                    PyObject *res = mpmath_normalize_pylong(t.sign, tman, t.exp - p_off, bc, prec, rnd, 1);
                    Py_DECREF(tman);
                    return res;
                }
            }
            if (s.fits_u128 && t.fits_u128 && t.bc + neg_offset <= 126 && s.bc <= 126) {
                mp_u128 sh_t = t.man_u128 << neg_offset;
                mp_u128 man;
                int rsign = s.sign;
                if (s.sign == t.sign) {
                    man = s.man_u128 + sh_t;
                }
                else {
                    if (s.man_u128 >= sh_t) {
                        man = s.man_u128 - sh_t;
                        rsign = s.sign;
                    }
                    else {
                        man = sh_t - s.man_u128;
                        rsign = t.sign;
                    }
                }
                int bc = mpmath_bitcount_u128(man);
                return mpmath_normalize_u128(rsign, man, s.exp, bc, prec ? prec : bc, rnd);
            }
            PyObject *off_o = PyLong_FromSsize_t(neg_offset);
            if (off_o == NULL) {
                return NULL;
            }
            PyObject *sh_t = PyNumber_Lshift(t.man_obj, off_o);
            Py_DECREF(off_o);
            if (sh_t == NULL) {
                return NULL;
            }
            PyObject *man_o = NULL;
            int rsign = s.sign;
            if (s.sign == t.sign) {
                man_o = PyNumber_Add(s.man_obj, sh_t);
            }
            else {
                int cmp = PyObject_RichCompareBool(s.man_obj, sh_t, Py_GE);
                if (cmp < 0) {
                    Py_DECREF(sh_t);
                    return NULL;
                }
                if (cmp) {
                    man_o = PyNumber_Subtract(s.man_obj, sh_t);
                    rsign = s.sign;
                }
                else {
                    man_o = PyNumber_Subtract(sh_t, s.man_obj);
                    rsign = t.sign;
                }
            }
            Py_DECREF(sh_t);
            if (man_o == NULL) {
                return NULL;
            }
            Py_ssize_t bc = mpmath_bitcount_pylong(man_o);
            PyObject *res = mpmath_normalize_pylong(rsign, man_o, s.exp, bc, prec ? prec : bc, rnd, 1);
            Py_DECREF(man_o);
            return res;
        }
    }

    /* Special values and zeros */
    PyObject *t_neg_tuple = NULL;
    if (is_sub) {
        t_neg_tuple = mpmath_c_mpf_neg(t_in, 0, 'd');
        if (t_neg_tuple == NULL || !mpmath_unpack_raw(t_neg_tuple, &t)) {
            Py_XDECREF(t_neg_tuple);
            return NULL;
        }
    }
    PyObject *result = NULL;
    if (s.is_zero_man) {
        if (s.exp != 0) {
            if (mpmath_raw_equal_exact(&s, &t) || !t.is_zero_man || t.exp == 0) {
                result = Py_NewRef(s.raw_tuple);
            }
            else {
                result = mpmath_get_special_tuple(4); /* fnan */
            }
        }
        else if (!t.is_zero_man) {
            result = mpmath_normalize_pylong(t.sign, t.man_obj, t.exp, t.bc,
                                             prec ? prec : t.bc, rnd, 1);
        }
        else {
            result = Py_NewRef(t.raw_tuple);
        }
    }
    else if (t.exp != 0) {
        result = Py_NewRef(t.raw_tuple);
    }
    else {
        result = mpmath_normalize_pylong(s.sign, s.man_obj, s.exp, s.bc,
                                         prec ? prec : s.bc, rnd, 1);
    }
    Py_XDECREF(t_neg_tuple);
    return result;
}

static PyObject *
mpmath_c_mpf_mul(const _PyMpmathRaw *s, const _PyMpmathRaw *t, Py_ssize_t prec, int rnd)
{
    int sign = s->sign ^ t->sign;
    if (!s->is_zero_man && !t->is_zero_man) {
        if (s->fits_u128 && t->fits_u128 && (s->bc + t->bc) <= 128) {
            mp_u128 man = s->man_u128 * t->man_u128;
            Py_ssize_t bc = s->bc + t->bc - 1;
            bc += (Py_ssize_t)(man >> bc);
            if (prec > 0) {
                return mpmath_normalize_u128(sign, man, s->exp + t->exp, bc, prec, rnd);
            }
            PyObject *man_o = mpmath_pylong_from_u128(man, 0);
            return mpmath_make_4tuple_ssizet(sign, man_o, s->exp + t->exp, bc);
        }
        PyObject *man_o = PyNumber_Multiply(s->man_obj, t->man_obj);
        if (man_o == NULL) {
            return NULL;
        }
        Py_ssize_t bc = mpmath_bitcount_pylong(man_o);
        if (prec > 0) {
            PyObject *res = mpmath_normalize_pylong(sign, man_o, s->exp + t->exp, bc, prec, rnd, 1);
            Py_DECREF(man_o);
            return res;
        }
        return mpmath_make_4tuple_ssizet(sign, man_o, s->exp + t->exp, bc);
    }
    int s_special = s->is_zero_man && (s->exp != 0);
    int t_special = t->is_zero_man && (t->exp != 0);
    if (!s_special && !t_special) {
        return mpmath_get_special_tuple(0); /* fzero */
    }
    if (mpmath_raw_is_nan(s) || mpmath_raw_is_nan(t)) {
        return mpmath_get_special_tuple(4); /* fnan */
    }
    const _PyMpmathRaw *sp = s;
    const _PyMpmathRaw *tp = t;
    if (t_special) {
        sp = t;
        tp = s;
    }
    if (mpmath_raw_is_zero(tp)) {
        return mpmath_get_special_tuple(4); /* fnan */
    }
    int prod_sign = mpmath_raw_sign(sp) * mpmath_raw_sign(tp);
    return mpmath_get_special_tuple(prod_sign > 0 ? 2 : 3);
}

static PyObject *
mpmath_c_mpf_mul_int(const _PyMpmathRaw *s, PyObject *n_obj, Py_ssize_t prec, int rnd)
{
    if (s->is_zero_man) {
        PyObject *t_tup = mpmath_c_from_man_exp(n_obj, 0, 0, 'd');
        if (t_tup == NULL) {
            return NULL;
        }
        _PyMpmathRaw t;
        if (!mpmath_unpack_raw(t_tup, &t)) {
            Py_DECREF(t_tup);
            return NULL;
        }
        PyObject *res = mpmath_c_mpf_mul(s, &t, prec, rnd);
        Py_DECREF(t_tup);
        return res;
    }
    int n_sign = 0;
    mp_u128 n_u128 = 0;
    if (mpmath_pylong_to_u128(n_obj, &n_sign, &n_u128)) {
        if (n_u128 == 0) {
            return mpmath_get_special_tuple(0);
        }
        int n_bc = mpmath_bitcount_u128(n_u128);
        if (s->fits_u128 && (s->bc + n_bc) <= 128) {
            mp_u128 man = s->man_u128 * n_u128;
            int bc = mpmath_bitcount_u128(man);
            return mpmath_normalize_u128(s->sign ^ n_sign, man, s->exp, bc, prec, rnd);
        }
    }
    if (!PyLong_Check(n_obj)) {
        return NULL;
    }
    if (_PyLong_IsZero((PyLongObject *)n_obj)) {
        return mpmath_get_special_tuple(0);
    }
    int sign = s->sign;
    PyObject *abs_n = NULL;
    if (_PyLong_IsNegative((PyLongObject *)n_obj)) {
        sign ^= 1;
        abs_n = PyNumber_Negative(n_obj);
        if (abs_n == NULL) {
            return NULL;
        }
    }
    else {
        abs_n = Py_NewRef(n_obj);
    }
    PyObject *man_o = PyNumber_Multiply(s->man_obj, abs_n);
    Py_DECREF(abs_n);
    if (man_o == NULL) {
        return NULL;
    }
    Py_ssize_t bc = mpmath_bitcount_pylong(man_o);
    PyObject *res = mpmath_normalize_pylong(sign, man_o, s->exp, bc, prec, rnd, 0);
    Py_DECREF(man_o);
    return res;
}

static PyObject *
mpmath_c_mpf_div(const _PyMpmathRaw *s, const _PyMpmathRaw *t, Py_ssize_t prec, int rnd)
{
    if (s->is_zero_man || t->is_zero_man) {
        if (mpmath_raw_is_zero(s)) {
            if (mpmath_raw_is_zero(t)) {
                PyErr_SetNone(PyExc_ZeroDivisionError);
                return NULL;
            }
            if (mpmath_raw_is_nan(t)) {
                return mpmath_get_special_tuple(4);
            }
            return mpmath_get_special_tuple(0);
        }
        if (mpmath_raw_is_zero(t)) {
            PyErr_SetNone(PyExc_ZeroDivisionError);
            return NULL;
        }
        int s_special = s->is_zero_man && (s->exp != 0);
        int t_special = t->is_zero_man && (t->exp != 0);
        if (s_special && t_special) {
            return mpmath_get_special_tuple(4);
        }
        if (mpmath_raw_is_nan(s) || mpmath_raw_is_nan(t)) {
            return mpmath_get_special_tuple(4);
        }
        if (!t_special) {
            int prod_sign = mpmath_raw_sign(s) * mpmath_raw_sign(t);
            return mpmath_get_special_tuple(prod_sign > 0 ? 2 : 3);
        }
        return mpmath_get_special_tuple(0);
    }
    int sign = s->sign ^ t->sign;
    if (t->fits_u128 && t->man_u128 == 1) {
        if (s->fits_u128) {
            return mpmath_normalize_u128(sign, s->man_u128, s->exp - t->exp, s->bc, prec, rnd);
        }
        return mpmath_normalize_pylong(sign, s->man_obj, s->exp - t->exp, s->bc, prec, rnd, 1);
    }
    Py_ssize_t extra = prec - s->bc + t->bc + 5;
    if (extra < 5) {
        extra = 5;
    }
    if (s->fits_u128 && t->fits_u128 && (s->bc + extra) <= 126) {
        mp_u128 num = s->man_u128 << extra;
        mp_u128 quot = num / t->man_u128;
        mp_u128 rem = num % t->man_u128;
        if (rem != 0) {
            quot = (quot << 1) | 1;
            extra += 1;
        }
        int bc = mpmath_bitcount_u128(quot);
        return mpmath_normalize_u128(sign, quot, s->exp - t->exp - extra, bc, prec, rnd);
    }
    PyObject *ext_o = PyLong_FromSsize_t(extra);
    if (ext_o == NULL) {
        return NULL;
    }
    PyObject *num_o = PyNumber_Lshift(s->man_obj, ext_o);
    Py_DECREF(ext_o);
    if (num_o == NULL) {
        return NULL;
    }
    PyObject *dm = PyNumber_Divmod(num_o, t->man_obj);
    Py_DECREF(num_o);
    if (dm == NULL) {
        return NULL;
    }
    PyObject *quot_o = PyTuple_GET_ITEM(dm, 0);
    PyObject *rem_o = PyTuple_GET_ITEM(dm, 1);
    if (!_PyLong_IsZero((PyLongObject *)rem_o)) {
        PyObject *one = _PyLong_GetSmallInt_internal(1);
        PyObject *q_sh = PyNumber_Lshift(quot_o, one);
        if (q_sh == NULL) {
            Py_DECREF(dm);
            return NULL;
        }
        PyObject *q_inc = PyNumber_Add(q_sh, one);
        Py_DECREF(q_sh);
        Py_DECREF(dm);
        if (q_inc == NULL) {
            return NULL;
        }
        extra += 1;
        Py_ssize_t bc = mpmath_bitcount_pylong(q_inc);
        PyObject *res = mpmath_normalize_pylong(sign, q_inc, s->exp - t->exp - extra, bc, prec, rnd, 1);
        Py_DECREF(q_inc);
        return res;
    }
    Py_ssize_t bc = mpmath_bitcount_pylong(quot_o);
    PyObject *res = mpmath_normalize_pylong(sign, quot_o, s->exp - t->exp - extra, bc, prec, rnd, 0);
    Py_DECREF(dm);
    return res;
}

static PyObject *
mpmath_c_mpf_rdiv_int(PyObject *n_obj, const _PyMpmathRaw *t, Py_ssize_t prec, int rnd)
{
    int n_sign = 0;
    mp_u128 n_u128 = 0;
    int n_fits = mpmath_pylong_to_u128(n_obj, &n_sign, &n_u128);
    if ((n_fits && n_u128 == 0) || t->is_zero_man) {
        PyObject *s_tup = mpmath_c_from_man_exp(n_obj, 0, 0, 'd');
        if (s_tup == NULL) {
            return NULL;
        }
        _PyMpmathRaw s;
        if (!mpmath_unpack_raw(s_tup, &s)) {
            Py_DECREF(s_tup);
            return NULL;
        }
        PyObject *res = mpmath_c_mpf_div(&s, t, prec, rnd);
        Py_DECREF(s_tup);
        return res;
    }
    int sign = t->sign ^ n_sign;
    Py_ssize_t extra = prec + t->bc + 5;
    if (n_fits && t->fits_u128) {
        int n_bc = mpmath_bitcount_u128(n_u128);
        if (n_bc + extra <= 126) {
            mp_u128 num = n_u128 << extra;
            mp_u128 quot = num / t->man_u128;
            mp_u128 rem = num % t->man_u128;
            if (rem != 0) {
                quot = (quot << 1) | 1;
                extra += 1;
            }
            int bc = mpmath_bitcount_u128(quot);
            return mpmath_normalize_u128(sign, quot, -t->exp - extra, bc, prec, rnd);
        }
    }
    PyObject *abs_n = _PyLong_IsNegative((PyLongObject *)n_obj)
        ? PyNumber_Negative(n_obj)
        : Py_NewRef(n_obj);
    if (abs_n == NULL) {
        return NULL;
    }
    PyObject *ext_o = PyLong_FromSsize_t(extra);
    if (ext_o == NULL) {
        Py_DECREF(abs_n);
        return NULL;
    }
    PyObject *num_o = PyNumber_Lshift(abs_n, ext_o);
    Py_DECREF(ext_o);
    Py_DECREF(abs_n);
    if (num_o == NULL) {
        return NULL;
    }
    PyObject *dm = PyNumber_Divmod(num_o, t->man_obj);
    Py_DECREF(num_o);
    if (dm == NULL) {
        return NULL;
    }
    PyObject *quot_o = PyTuple_GET_ITEM(dm, 0);
    PyObject *rem_o = PyTuple_GET_ITEM(dm, 1);
    if (!_PyLong_IsZero((PyLongObject *)rem_o)) {
        PyObject *one = _PyLong_GetSmallInt_internal(1);
        PyObject *q_sh = PyNumber_Lshift(quot_o, one);
        if (q_sh == NULL) {
            Py_DECREF(dm);
            return NULL;
        }
        PyObject *q_inc = PyNumber_Add(q_sh, one);
        Py_DECREF(q_sh);
        Py_DECREF(dm);
        if (q_inc == NULL) {
            return NULL;
        }
        extra += 1;
        Py_ssize_t bc = mpmath_bitcount_pylong(q_inc);
        PyObject *res = mpmath_normalize_pylong(sign, q_inc, -t->exp - extra, bc, prec, rnd, 1);
        Py_DECREF(q_inc);
        return res;
    }
    Py_ssize_t bc = mpmath_bitcount_pylong(quot_o);
    PyObject *res = mpmath_normalize_pylong(sign, quot_o, -t->exp - extra, bc, prec, rnd, 0);
    Py_DECREF(dm);
    return res;
}

static int
mpmath_c_mpf_cmp(const _PyMpmathRaw *s, const _PyMpmathRaw *t, int *out_cmp)
{
    if (s->is_zero_man || t->is_zero_man) {
        if (mpmath_raw_is_zero(s)) {
            *out_cmp = -mpmath_raw_sign(t);
            return 1;
        }
        if (mpmath_raw_is_zero(t)) {
            *out_cmp = mpmath_raw_sign(s);
            return 1;
        }
        if (mpmath_raw_equal_exact(s, t)) {
            *out_cmp = 0;
            return 1;
        }
        if (mpmath_raw_is_nan(t) || mpmath_raw_is_inf(s) || mpmath_raw_is_ninf(t)) {
            *out_cmp = 1;
            return 1;
        }
        *out_cmp = -1;
        return 1;
    }
    if (s->sign != t->sign) {
        *out_cmp = (s->sign == 0) ? 1 : -1;
        return 1;
    }
    if (s->exp == t->exp) {
        if (s->fits_u128 && t->fits_u128) {
            if (s->man_u128 == t->man_u128) {
                *out_cmp = 0;
            }
            else if (s->man_u128 > t->man_u128) {
                *out_cmp = s->sign ? -1 : 1;
            }
            else {
                *out_cmp = s->sign ? 1 : -1;
            }
            return 1;
        }
        int eq = PyObject_RichCompareBool(s->man_obj, t->man_obj, Py_EQ);
        if (eq < 0) {
            return 0;
        }
        if (eq) {
            *out_cmp = 0;
            return 1;
        }
        int gt = PyObject_RichCompareBool(s->man_obj, t->man_obj, Py_GT);
        if (gt < 0) {
            return 0;
        }
        *out_cmp = gt ? (s->sign ? -1 : 1) : (s->sign ? 1 : -1);
        return 1;
    }
    Py_ssize_t a = s->bc + s->exp;
    Py_ssize_t b = t->bc + t->exp;
    if (a != b) {
        if (s->sign) {
            *out_cmp = (a < b) ? 1 : -1;
        }
        else {
            *out_cmp = (a < b) ? -1 : 1;
        }
        return 1;
    }
    PyObject *delta = mpmath_c_mpf_add(s, t, 5, 'f', 1);
    if (delta == NULL) {
        return 0;
    }
    _PyMpmathRaw d_raw;
    if (!mpmath_unpack_raw(delta, &d_raw)) {
        Py_DECREF(delta);
        return 0;
    }
    *out_cmp = d_raw.sign ? -1 : 1;
    Py_DECREF(delta);
    return 1;
}

/* =========================================================================
 * Multi-limb fixed-point kernel for exp_basecase, exp_fixed, cos_sin_basecase,
 * log_taylor_cached, and isqrt (supports up to 8x64 = 512 bits in stack limbs)
 * ========================================================================= */

#define MP_MAX_LIMBS 8

/* Unsigned 128x128 -> (prod >> shift) when shift <= 124 and a, b < 2^(shift+3) */
static inline mp_u128
mpmath_mul_rshift_u128(mp_u128 a, mp_u128 b, int shift)
{
    if (((a | b) >> 64) == 0) {
        return (a * b) >> shift;
    }
    uint64_t a0 = (uint64_t)a, a1 = (uint64_t)(a >> 64);
    uint64_t b0 = (uint64_t)b, b1 = (uint64_t)(b >> 64);
    mp_u128 p00 = (mp_u128)a0 * b0;
    mp_u128 p01 = (mp_u128)a0 * b1;
    mp_u128 p10 = (mp_u128)a1 * b0;
    mp_u128 p11 = (mp_u128)a1 * b1;

    uint64_t w0 = (uint64_t)p00;
    mp_u128 mid = (p00 >> 64) + (uint64_t)p01 + (uint64_t)p10;
    uint64_t w1 = (uint64_t)mid;
    mp_u128 hi = (mid >> 64) + (p01 >> 64) + (p10 >> 64) + p11;
    uint64_t w2 = (uint64_t)hi;
    uint64_t w3 = (uint64_t)(hi >> 64);

    if (shift < 64) {
        mp_u128 lo128 = ((mp_u128)w1 << 64) | w0;
        mp_u128 hi128 = ((mp_u128)w3 << 64) | w2;
        return (lo128 >> shift) | (hi128 << (128 - shift));
    }
    else {
        int s = shift - 64;
        mp_u128 mid128 = ((mp_u128)w2 << 64) | w1;
        if (s == 0) {
            return mid128;
        }
        return (mid128 >> s) | ((mp_u128)w3 << (128 - s));
    }
}

/* Signed Python floor right-shift of (a * b) >> shift for |a|, |b| < 2^120 */
static inline mp_i128
mpmath_mul_rshift_i128(mp_i128 a, mp_i128 b, int shift, mp_u128 u_abs_a, int a_neg, mp_u128 u_abs_b, int b_neg)
{
    if (u_abs_a == 0 || u_abs_b == 0) {
        return 0;
    }
    int prod_neg = a_neg ^ b_neg;
    if (((u_abs_a | u_abs_b) >> 64) == 0) {
        mp_u128 p = u_abs_a * u_abs_b;
        mp_u128 q = p >> shift;
        if (prod_neg) {
            mp_u128 mask = (shift >= 128) ? ~(mp_u128)0 : (((mp_u128)1 << shift) - 1);
            if ((p & mask) != 0) {
                q += 1;
            }
            return -(mp_i128)q;
        }
        return (mp_i128)q;
    }
    uint64_t a0 = (uint64_t)u_abs_a, a1 = (uint64_t)(u_abs_a >> 64);
    uint64_t b0 = (uint64_t)u_abs_b, b1 = (uint64_t)(u_abs_b >> 64);
    mp_u128 p00 = (mp_u128)a0 * b0;
    mp_u128 p01 = (mp_u128)a0 * b1;
    mp_u128 p10 = (mp_u128)a1 * b0;
    mp_u128 p11 = (mp_u128)a1 * b1;

    uint64_t w0 = (uint64_t)p00;
    mp_u128 mid = (p00 >> 64) + (uint64_t)p01 + (uint64_t)p10;
    uint64_t w1 = (uint64_t)mid;
    mp_u128 hi = (mid >> 64) + (p01 >> 64) + (p10 >> 64) + p11;
    uint64_t w2 = (uint64_t)hi;
    uint64_t w3 = (uint64_t)(hi >> 64);

    mp_u128 q;
    int has_rem = 0;
    if (shift < 64) {
        mp_u128 lo128 = ((mp_u128)w1 << 64) | w0;
        mp_u128 hi128 = ((mp_u128)w3 << 64) | w2;
        q = (lo128 >> shift) | (hi128 << (128 - shift));
        if (shift > 0 && (w0 & ((1ULL << shift) - 1)) != 0) {
            has_rem = 1;
        }
    }
    else {
        int s = shift - 64;
        mp_u128 mid128 = ((mp_u128)w2 << 64) | w1;
        q = (s == 0) ? mid128 : ((mid128 >> s) | ((mp_u128)w3 << (128 - s)));
        if (w0 != 0 || (s > 0 && (w1 & ((1ULL << s) - 1)) != 0)) {
            has_rem = 1;
        }
    }
    if (prod_neg) {
        if (has_rem) {
            q += 1;
        }
        return -(mp_i128)q;
    }
    return (mp_i128)q;
}

static inline int
mpmath_exp_basecase_u128(mp_u128 x_abs, int x_neg, int prec, mp_u128 *out_res)
{
    int r = (int)sqrt((double)prec);
    int wp = prec + r;
    if (wp > 120) {
        return 0;
    }
    if (x_abs >= ((mp_u128)1 << (wp + 2))) {
        return 0;
    }
    mp_u128 s0 = (mp_u128)1 << wp;
    mp_u128 s1 = s0;
    uint64_t k = 2;
    mp_u128 x2 = mpmath_mul_rshift_u128(x_abs, x_abs, wp);
    mp_u128 a = x2;
    while (a != 0) {
        a /= k;
        s0 += a;
        k++;
        a /= k;
        s1 += a;
        k++;
        a = mpmath_mul_rshift_u128(a, x2, wp);
    }
    mp_i128 s1_signed = mpmath_mul_rshift_i128(0, 0, wp, s1, 0, x_abs, x_neg);
    mp_u128 s = (s1_signed >= 0)
        ? (s0 + (mp_u128)s1_signed)
        : (s0 - (mp_u128)(-s1_signed));
    int u = r;
    while (r > 0) {
        s = mpmath_mul_rshift_u128(s, s, wp);
        r--;
    }
    *out_res = s >> u;
    return 1;
}

/* Multi-limb (up to 8x64 = 512 bits) exp_basecase for 100 < prec <= 440 (e.g. dps=100) */
static inline int
mpmath_limbs_is_zero(const uint64_t *a, int n)
{
    for (int i = 0; i < n; i++) {
        if (a[i] != 0) {
            return 0;
        }
    }
    return 1;
}

static inline void
mpmath_limbs_div_u64(uint64_t *a, int n, uint64_t k)
{
    mp_u128 rem = 0;
    for (int i = n - 1; i >= 0; i--) {
        mp_u128 cur = (rem << 64) | a[i];
        a[i] = (uint64_t)(cur / k);
        rem = cur % k;
    }
}

static inline void
mpmath_limbs_add(uint64_t *dst, const uint64_t *src, int n)
{
    uint64_t carry = 0;
    for (int i = 0; i < n; i++) {
        mp_u128 sum = (mp_u128)dst[i] + src[i] + carry;
        dst[i] = (uint64_t)sum;
        carry = (uint64_t)(sum >> 64);
    }
}

static inline void
mpmath_limbs_sub(uint64_t *dst, const uint64_t *src, int n)
{
    uint64_t borrow = 0;
    for (int i = 0; i < n; i++) {
        mp_u128 diff = (mp_u128)dst[i] - src[i] - borrow;
        dst[i] = (uint64_t)diff;
        borrow = (diff >> 127) ? 1 : 0;
    }
}

static inline int
mpmath_limbs_mul_rshift(uint64_t *out, const uint64_t *a, const uint64_t *b, int n, int wp)
{
    uint64_t prod[2 * MP_MAX_LIMBS];
    memset(prod, 0, sizeof(uint64_t) * 2 * n);
    for (int i = 0; i < n; i++) {
        uint64_t ai = a[i];
        if (ai == 0) {
            continue;
        }
        uint64_t carry = 0;
        for (int j = 0; j < n; j++) {
            mp_u128 cur = (mp_u128)ai * b[j] + prod[i + j] + carry;
            prod[i + j] = (uint64_t)cur;
            carry = (uint64_t)(cur >> 64);
        }
        prod[i + n] += carry;
    }
    int word_shift = wp / 64;
    int bit_shift = wp % 64;
    int has_rem = 0;
    for (int i = 0; i < word_shift; i++) {
        if (prod[i] != 0) {
            has_rem = 1;
            break;
        }
    }
    if (!has_rem && bit_shift > 0 && (prod[word_shift] & ((1ULL << bit_shift) - 1)) != 0) {
        has_rem = 1;
    }
    for (int i = 0; i < n; i++) {
        int src_i = i + word_shift;
        uint64_t lo = (src_i < 2 * n) ? prod[src_i] : 0;
        if (bit_shift == 0) {
            out[i] = lo;
        }
        else {
            uint64_t hi = (src_i + 1 < 2 * n) ? prod[src_i + 1] : 0;
            out[i] = (lo >> bit_shift) | (hi << (64 - bit_shift));
        }
    }
    return has_rem;
}

static int
mpmath_pylong_to_limbs(PyObject *obj, uint64_t *limbs, int n_limbs, int *out_neg)
{
    if (!PyLong_Check(obj)) {
        return 0;
    }
    memset(limbs, 0, sizeof(uint64_t) * n_limbs);
    PyLongObject *v = (PyLongObject *)obj;
    if (_PyLong_IsZero(v)) {
        *out_neg = 0;
        return 1;
    }
    *out_neg = _PyLong_IsNegative(v) ? 1 : 0;
    Py_ssize_t ndigits = _PyLong_DigitCount(v);
    Py_ssize_t total_bits = (ndigits - 1) * PyLong_SHIFT +
                            mpmath_bitcount_u64((uint64_t)v->long_value.ob_digit[ndigits - 1]);
    if (total_bits > n_limbs * 64 - 4) {
        return 0;
    }
    for (Py_ssize_t i = 0; i < ndigits; i++) {
        uint64_t d = (uint64_t)v->long_value.ob_digit[i];
        Py_ssize_t bit_pos = i * PyLong_SHIFT;
        int w_idx = (int)(bit_pos / 64);
        int b_off = (int)(bit_pos % 64);
        limbs[w_idx] |= (d << b_off);
        if (b_off + PyLong_SHIFT > 64 && w_idx + 1 < n_limbs) {
            limbs[w_idx + 1] |= (d >> (64 - b_off));
        }
    }
    return 1;
}

static PyObject *
mpmath_pylong_from_limbs(const uint64_t *limbs, int n_limbs)
{
    int top_bit = 0;
    for (int i = n_limbs - 1; i >= 0; i--) {
        if (limbs[i] != 0) {
            top_bit = i * 64 + mpmath_bitcount_u64(limbs[i]);
            break;
        }
    }
    if (top_bit == 0) {
        return PyLong_FromLong(0);
    }
    if (top_bit <= 126) {
        mp_u128 u = limbs[0] | ((mp_u128)limbs[1] << 64);
        return mpmath_pylong_from_u128(u, 0);
    }
    int ndigits = (top_bit + PyLong_SHIFT - 1) / PyLong_SHIFT;
_Py_COMP_DIAG_PUSH
_Py_COMP_DIAG_IGNORE_DEPR_DECLS
    PyLongObject *res = _PyLong_New(ndigits);
_Py_COMP_DIAG_POP
    if (res == NULL) {
        return NULL;
    }
    for (int i = 0; i < ndigits; i++) {
        int bit_pos = i * PyLong_SHIFT;
        int w_idx = bit_pos / 64;
        int b_off = bit_pos % 64;
        uint64_t val = limbs[w_idx] >> b_off;
        if (b_off + PyLong_SHIFT > 64 && w_idx + 1 < n_limbs) {
            val |= limbs[w_idx + 1] << (64 - b_off);
        }
        res->long_value.ob_digit[i] = (digit)(val & PyLong_MASK);
    }
    while (ndigits > 0 && res->long_value.ob_digit[ndigits - 1] == 0) {
        ndigits--;
    }
    _PyLong_SetSignAndDigitCount(res, ndigits == 0 ? 0 : 1, ndigits);
    return (PyObject *)res;
}

static PyObject *
mpmath_c_exp_basecase(PyObject *x_obj, Py_ssize_t prec)
{
    if (prec <= 0 || prec > 440) {
        return NULL;
    }
    int r = (int)sqrt((double)prec);
    int wp = (int)prec + r;
    int x_neg = 0;
    mp_u128 x_u128 = 0;
    if (wp <= 120 && mpmath_pylong_to_u128(x_obj, &x_neg, &x_u128)) {
        mp_u128 res_u128 = 0;
        if (mpmath_exp_basecase_u128(x_u128, x_neg, (int)prec, &res_u128)) {
            return mpmath_pylong_from_u128(res_u128, 0);
        }
    }
    int n_limbs = (wp + 4 + 63) / 64;
    if (n_limbs > MP_MAX_LIMBS) {
        return NULL;
    }
    uint64_t x_limbs[MP_MAX_LIMBS];
    if (!mpmath_pylong_to_limbs(x_obj, x_limbs, n_limbs, &x_neg)) {
        return NULL;
    }
    uint64_t s0[MP_MAX_LIMBS], s1[MP_MAX_LIMBS], x2[MP_MAX_LIMBS], a[MP_MAX_LIMBS], tmp[MP_MAX_LIMBS];
    memset(s0, 0, sizeof(uint64_t) * n_limbs);
    memset(s1, 0, sizeof(uint64_t) * n_limbs);
    s0[wp / 64] = 1ULL << (wp % 64);
    s1[wp / 64] = 1ULL << (wp % 64);

    mpmath_limbs_mul_rshift(x2, x_limbs, x_limbs, n_limbs, wp);
    memcpy(a, x2, sizeof(uint64_t) * n_limbs);
    uint64_t k = 2;
    while (!mpmath_limbs_is_zero(a, n_limbs)) {
        mpmath_limbs_div_u64(a, n_limbs, k);
        mpmath_limbs_add(s0, a, n_limbs);
        k++;
        mpmath_limbs_div_u64(a, n_limbs, k);
        mpmath_limbs_add(s1, a, n_limbs);
        k++;
        mpmath_limbs_mul_rshift(tmp, a, x2, n_limbs, wp);
        memcpy(a, tmp, sizeof(uint64_t) * n_limbs);
    }
    int has_rem = mpmath_limbs_mul_rshift(tmp, s1, x_limbs, n_limbs, wp);
    if (x_neg && !mpmath_limbs_is_zero(x_limbs, n_limbs)) {
        if (has_rem) {
            uint64_t one_limb[MP_MAX_LIMBS];
            memset(one_limb, 0, sizeof(uint64_t) * n_limbs);
            one_limb[0] = 1;
            mpmath_limbs_add(tmp, one_limb, n_limbs);
        }
        mpmath_limbs_sub(s0, tmp, n_limbs);
    }
    else {
        mpmath_limbs_add(s0, tmp, n_limbs);
    }
    int u = r;
    while (r > 0) {
        mpmath_limbs_mul_rshift(tmp, s0, s0, n_limbs, wp);
        memcpy(s0, tmp, sizeof(uint64_t) * n_limbs);
        r--;
    }
    /* Return s0 >> u */
    if (u > 0) {
        for (int i = 0; i < n_limbs; i++) {
            uint64_t lo = s0[i] >> u;
            uint64_t hi = (i + 1 < n_limbs) ? (s0[i + 1] << (64 - u)) : 0;
            s0[i] = lo | hi;
        }
    }
    return mpmath_pylong_from_limbs(s0, n_limbs);
}

static PyObject *
mpmath_c_exp_fixed(PyObject *x_obj, Py_ssize_t prec, PyObject *ln2_obj)
{
    if (ln2_obj == NULL || ln2_obj == Py_None || prec <= 0 || prec > 110) {
        return NULL;
    }
    int x_neg = 0, ln2_neg = 0;
    mp_u128 x_abs = 0, ln2_u128 = 0;
    if (!mpmath_pylong_to_u128(x_obj, &x_neg, &x_abs) ||
        !mpmath_pylong_to_u128(ln2_obj, &ln2_neg, &ln2_u128) ||
        ln2_neg || ln2_u128 == 0)
    {
        return NULL;
    }
    int64_t n;
    mp_u128 t;
    if (!x_neg) {
        n = (int64_t)(x_abs / ln2_u128);
        t = x_abs % ln2_u128;
    }
    else {
        mp_u128 q = x_abs / ln2_u128;
        mp_u128 rem = x_abs % ln2_u128;
        if (rem != 0) {
            n = -(int64_t)q - 1;
            t = ln2_u128 - rem;
        }
        else {
            n = -(int64_t)q;
            t = 0;
        }
    }
    mp_u128 v = 0;
    if (!mpmath_exp_basecase_u128(t, 0, (int)prec, &v)) {
        return NULL;
    }
    if (n >= 0) {
        if (prec + n <= 124) {
            return mpmath_pylong_from_u128(v << n, 0);
        }
        PyObject *v_o = mpmath_pylong_from_u128(v, 0);
        if (v_o == NULL) {
            return NULL;
        }
        PyObject *n_o = PyLong_FromLongLong(n);
        if (n_o == NULL) {
            Py_DECREF(v_o);
            return NULL;
        }
        PyObject *res = PyNumber_Lshift(v_o, n_o);
        Py_DECREF(v_o);
        Py_DECREF(n_o);
        return res;
    }
    else {
        int64_t rsh = -n;
        if (rsh >= 128) {
            return PyLong_FromLong(0);
        }
        return mpmath_pylong_from_u128(v >> rsh, 0);
    }
}

static PyObject *
mpmath_c_cos_sin_basecase(PyFunctionObject *func, PyObject *x_obj, Py_ssize_t prec)
{
    /* COS_SIN_CACHE_PREC = 400, COS_SIN_CACHE_STEP = 8 */
    if (prec <= 8 || prec > 114) {
        return NULL;
    }
    int x_neg = 0;
    mp_u128 x_u128 = 0;
    if (!mpmath_pylong_to_u128(x_obj, &x_neg, &x_u128) || x_neg) {
        return NULL;
    }
    int precs = (int)prec - 8;
    mp_u128 t_u128 = x_u128 >> precs;
    if (t_u128 > 4096) {
        return NULL;
    }
    PyObject *globals = PyFunction_GET_GLOBALS((PyObject *)func);
    if (!PyDict_CheckExact(globals)) {
        return NULL;
    }
    PyObject *cache = PyDict_GetItemString(globals, "cos_sin_cache");
    if (cache == NULL || !PyDict_CheckExact(cache)) {
        return NULL;
    }
    PyObject *n_key = PyLong_FromUnsignedLongLong((uint64_t)t_u128);
    if (n_key == NULL) {
        return NULL;
    }
    PyObject *entry = PyDict_GetItemWithError(cache, n_key);
    Py_DECREF(n_key);
    if (entry == NULL || !PyTuple_CheckExact(entry) || PyTuple_GET_SIZE(entry) != 2) {
        PyErr_Clear();
        return NULL;
    }
    PyObject *cos_t_400 = PyTuple_GET_ITEM(entry, 0);
    PyObject *sin_t_400 = PyTuple_GET_ITEM(entry, 1);
    PyObject *off_o = PyLong_FromSsize_t(400 - prec);
    if (off_o == NULL) {
        return NULL;
    }
    PyObject *ct_o = PyNumber_Rshift(cos_t_400, off_o);
    PyObject *st_o = (ct_o != NULL) ? PyNumber_Rshift(sin_t_400, off_o) : NULL;
    Py_DECREF(off_o);
    if (ct_o == NULL || st_o == NULL) {
        Py_XDECREF(ct_o);
        Py_XDECREF(st_o);
        PyErr_Clear();
        return NULL;
    }
    int ct_neg = 0, st_neg = 0;
    mp_u128 ct_u128 = 0, st_u128 = 0;
    int ok = mpmath_pylong_to_u128(ct_o, &ct_neg, &ct_u128) &&
             mpmath_pylong_to_u128(st_o, &st_neg, &st_u128) &&
             !ct_neg && !st_neg;
    Py_DECREF(ct_o);
    Py_DECREF(st_o);
    if (!ok) {
        return NULL;
    }
    mp_u128 x_rem = x_u128 - (t_u128 << precs);
    mp_i128 cos_v = (mp_i128)((mp_u128)1 << prec);
    mp_i128 sin_v = (mp_i128)x_rem;
    uint64_t k = 2;
    mp_u128 a_abs = mpmath_mul_rshift_u128(x_rem, x_rem, (int)prec);
    int a_neg = (a_abs != 0) ? 1 : 0;

    while (a_abs != 0) {
        /* a //= k; cos += a; k += 1; a = (a * x) >> prec */
        if (a_neg) {
            a_abs = (a_abs + k - 1) / k;
            cos_v -= (mp_i128)a_abs;
        }
        else {
            a_abs = a_abs / k;
            cos_v += (mp_i128)a_abs;
        }
        k++;
        if (a_abs == 0) {
            a_neg = 0;
        }
        else {
            mp_i128 a_next = mpmath_mul_rshift_i128(0, 0, (int)prec, a_abs, a_neg, x_rem, 0);
            if (a_next < 0) {
                a_abs = (mp_u128)(-a_next);
                a_neg = 1;
            }
            else {
                a_abs = (mp_u128)a_next;
                a_neg = 0;
            }
        }
        /* a //= k; sin += a; k += 1; a = -((a * x) >> prec) */
        if (a_neg) {
            a_abs = (a_abs + k - 1) / k;
            sin_v -= (mp_i128)a_abs;
        }
        else {
            a_abs = a_abs / k;
            sin_v += (mp_i128)a_abs;
        }
        k++;
        if (a_abs == 0) {
            a_neg = 0;
        }
        else {
            mp_i128 ax = mpmath_mul_rshift_i128(0, 0, (int)prec, a_abs, a_neg, x_rem, 0);
            mp_i128 a_next = -ax;
            if (a_next < 0) {
                a_abs = (mp_u128)(-a_next);
                a_neg = 1;
            }
            else {
                a_abs = (mp_u128)a_next;
                a_neg = 0;
            }
        }
    }
    if (cos_v < 0 || sin_v < 0) {
        return NULL;
    }
    mp_u128 u_cos = (mp_u128)cos_v;
    mp_u128 u_sin = (mp_u128)sin_v;
    /* Both cos*cos_t - sin*sin_t and sin*cos_t + cos*sin_t are >= 0 on [0, pi/2) */
    if (((u_cos | u_sin | ct_u128 | st_u128) >> 62) == 0) {
        mp_i128 c_prod = (mp_i128)(u_cos * ct_u128) - (mp_i128)(u_sin * st_u128);
        mp_i128 s_prod = (mp_i128)(u_sin * ct_u128) + (mp_i128)(u_cos * st_u128);
        mp_i128 c_out = c_prod >> prec;
        mp_i128 s_out = s_prod >> prec;
        PyObject *c_o = mpmath_pylong_from_u128(
            c_out < 0 ? (mp_u128)(-c_out) : (mp_u128)c_out, c_out < 0);
        PyObject *s_o = mpmath_pylong_from_u128(
            s_out < 0 ? (mp_u128)(-s_out) : (mp_u128)s_out, s_out < 0);
        if (c_o == NULL || s_o == NULL) {
            Py_XDECREF(c_o);
            Py_XDECREF(s_o);
            return NULL;
        }
        PyObject *res = PyTuple_New(2);
        if (res == NULL) {
            Py_DECREF(c_o);
            Py_DECREF(s_o);
            return NULL;
        }
        PyTuple_SET_ITEM(res, 0, c_o);
        PyTuple_SET_ITEM(res, 1, s_o);
        return res;
    }
    return NULL;
}

static PyObject *
mpmath_c_isqrt_fast(PyObject *x_obj, int is_fast)
{
    int x_neg = 0;
    mp_u128 x = 0;
    if (!mpmath_pylong_to_u128(x_obj, &x_neg, &x) || x_neg) {
        return NULL;
    }
    if (x == 0) {
        return PyLong_FromLong(0);
    }
    if ((x >> 50) == 0) {
        uint64_t r = (uint64_t)sqrt((double)(uint64_t)x);
        return PyLong_FromUnsignedLongLong(r);
    }
    if (is_fast) {
        uint64_t y = (uint64_t)sqrt((double)x);
        if ((x >> 100) != 0 && y != 0) {
            mp_u128 uy = ((mp_u128)y + x / y) >> 1;
            return mpmath_pylong_from_u128(uy, 0);
        }
        return PyLong_FromUnsignedLongLong(y);
    }
    mp_u128 r = (mp_u128)(sqrt((double)x) * 1.00000000000001) + 1;
    while (1) {
        mp_u128 y = (r + x / r) >> 1;
        if (y >= r) {
            return mpmath_pylong_from_u128(r, 0);
        }
        r = y;
    }
}

static PyObject *
mpmath_c_mpf_exp_full(const _PyMpmathRaw *s, Py_ssize_t prec, int rnd)
{
    if (s->is_zero_man) {
        if (s->exp == 0) {
            return mpmath_get_special_tuple(1); /* fone */
        }
        if (mpmath_raw_is_ninf(s)) {
            return mpmath_get_special_tuple(0); /* fzero */
        }
        return Py_NewRef(s->raw_tuple);
    }
    Py_ssize_t mag = s->bc + s->exp;
    Py_ssize_t wp = prec + 14;
    if (prec > 420 || mag < -wp || mag > 1) {
        return NULL;
    }
    Py_ssize_t offset = s->exp + wp;
    if (s->fits_u128 && wp + (int)sqrt((double)wp) <= 120) {
        mp_u128 t_abs = 0;
        int t_neg = s->sign;
        if (offset >= 0) {
            if (s->bc + offset > 120) {
                return NULL;
            }
            t_abs = s->man_u128 << offset;
        }
        else {
            Py_ssize_t rsh = -offset;
            if (rsh >= 128) {
                t_abs = s->sign ? 1 : 0;
            }
            else {
                t_abs = s->man_u128 >> rsh;
                if (s->sign && (s->man_u128 & (((mp_u128)1 << rsh) - 1)) != 0) {
                    t_abs += 1;
                }
            }
            if (t_abs == 0) {
                t_neg = 0;
            }
        }
        mp_u128 man_u128 = 0;
        if (mpmath_exp_basecase_u128(t_abs, t_neg, (int)wp, &man_u128)) {
            int bc = mpmath_bitcount_u128(man_u128);
            return mpmath_normalize_u128(0, man_u128, -wp, bc, prec, rnd);
        }
    }
    return NULL;
}

static PyObject *
mpmath_c_log_taylor_cached(PyFunctionObject *func, PyObject *x_obj, Py_ssize_t prec)
{
    /* LOG_TAYLOR_SHIFT = 7 */
    if (prec < 10 || prec > 114) {
        return NULL;
    }
    int x_neg = 0;
    mp_u128 x_u128 = 0;
    if (!mpmath_pylong_to_u128(x_obj, &x_neg, &x_u128) || x_neg || x_u128 == 0) {
        return NULL;
    }
    mp_u128 n_u128 = x_u128 >> (prec - 7);
    if (n_u128 > 4096) {
        return NULL;
    }
    PyObject *globals = PyFunction_GET_GLOBALS((PyObject *)func);
    if (!PyDict_CheckExact(globals)) {
        return NULL;
    }
    PyObject *steps = PyDict_GetItemString(globals, "cache_prec_steps");
    PyObject *cache = PyDict_GetItemString(globals, "log_taylor_cache");
    if (steps == NULL || !PyList_CheckExact(steps) ||
        prec >= PyList_GET_SIZE(steps) ||
        cache == NULL || !PyDict_CheckExact(cache))
    {
        return NULL;
    }
    PyObject *cached_prec_o = PyList_GET_ITEM(steps, prec);
    if (!PyLong_CheckExact(cached_prec_o) || !_PyLong_IsCompact((PyLongObject *)cached_prec_o)) {
        return NULL;
    }
    Py_ssize_t cached_prec = _PyLong_CompactValue((PyLongObject *)cached_prec_o);
    Py_ssize_t dprec = cached_prec - prec;
    if (dprec < 0) {
        return NULL;
    }
    PyObject *n_o = PyLong_FromUnsignedLongLong((uint64_t)n_u128);
    if (n_o == NULL) {
        return NULL;
    }
    PyObject *key = PyTuple_Pack(2, n_o, cached_prec_o);
    Py_DECREF(n_o);
    if (key == NULL) {
        return NULL;
    }
    PyObject *entry = PyDict_GetItemWithError(cache, key);
    Py_DECREF(key);
    if (entry == NULL || !PyTuple_CheckExact(entry) || PyTuple_GET_SIZE(entry) != 2) {
        PyErr_Clear();
        return NULL;
    }
    PyObject *log_a_cached = PyTuple_GET_ITEM(entry, 1);
    PyObject *dprec_o = PyLong_FromSsize_t(dprec);
    if (dprec_o == NULL) {
        return NULL;
    }
    PyObject *log_a_o = PyNumber_Rshift(log_a_cached, dprec_o);
    Py_DECREF(dprec_o);
    if (log_a_o == NULL) {
        PyErr_Clear();
        return NULL;
    }
    int la_neg = 0;
    mp_u128 la_u128 = 0;
    int ok = mpmath_pylong_to_u128(log_a_o, &la_neg, &la_u128);
    Py_DECREF(log_a_o);
    if (!ok) {
        return NULL;
    }
    mp_u128 a = n_u128 << (prec - 7);
    if (a == 0 || x_u128 < a) {
        return NULL;
    }
    mp_u128 diff = x_u128 - a;
    if (mpmath_bitcount_u128(diff) + prec > 126) {
        return NULL;
    }
    mp_u128 u = (diff << prec) / a;
    if (mpmath_bitcount_u128(u) + prec > 126) {
        return NULL;
    }
    mp_u128 denom = ((mp_u128)2 << prec) + u;
    mp_u128 v = (u << prec) / denom;
    mp_u128 v2 = mpmath_mul_rshift_u128(v, v, (int)prec);
    mp_u128 v4 = mpmath_mul_rshift_u128(v2, v2, (int)prec);
    mp_u128 s0 = v;
    mp_u128 s1 = v / 3;
    v = mpmath_mul_rshift_u128(v, v4, (int)prec);
    uint64_t k = 5;
    while (v != 0) {
        s0 += v / k;
        k += 2;
        s1 += v / k;
        v = mpmath_mul_rshift_u128(v, v4, (int)prec);
        k += 2;
    }
    s1 = mpmath_mul_rshift_u128(s1, v2, (int)prec);
    mp_u128 s = (s0 + s1) << 1;
    mp_i128 log_a_signed = la_neg ? -(mp_i128)la_u128 : (mp_i128)la_u128;
    mp_i128 total = log_a_signed + (mp_i128)s;
    return mpmath_pylong_from_u128(
        total < 0 ? (mp_u128)(-total) : (mp_u128)total, total < 0);
}

static int
mpmath_get_constant_fixed_u128(PyObject *globals, const char *fn_name,
                               Py_ssize_t prec, mp_u128 *out_val)
{
    if (globals == NULL || !PyDict_CheckExact(globals) || prec <= 0 || prec > 120) {
        return 0;
    }
    PyObject *g = PyDict_GetItemString(globals, fn_name);
    if (g == NULL || !PyFunction_Check(g)) {
        return 0;
    }
    PyObject *closure = ((PyFunctionObject *)g)->func_closure;
    if (closure == NULL || !PyTuple_CheckExact(closure) || PyTuple_GET_SIZE(closure) < 1) {
        return 0;
    }
    PyObject *cell = PyTuple_GET_ITEM(closure, 0);
    if (!PyCell_Check(cell) || PyCell_GET(cell) == NULL || !PyFunction_Check(PyCell_GET(cell))) {
        return 0;
    }
    PyObject *f_dict = ((PyFunctionObject *)PyCell_GET(cell))->func_dict;
    if (f_dict == NULL || !PyDict_CheckExact(f_dict)) {
        return 0;
    }
    PyObject *mp_o = PyDict_GetItemString(f_dict, "memo_prec");
    PyObject *mv_o = PyDict_GetItemString(f_dict, "memo_val");
    if (mp_o == NULL || mv_o == NULL || !PyLong_Check(mp_o) || !PyLong_Check(mv_o) ||
        !_PyLong_IsCompact((PyLongObject *)mp_o))
    {
        return 0;
    }
    Py_ssize_t memo_prec = _PyLong_CompactValue((PyLongObject *)mp_o);
    if (prec > memo_prec) {
        return 0;
    }
    PyObject *sh_o = PyLong_FromSsize_t(memo_prec - prec);
    if (sh_o == NULL) {
        return 0;
    }
    PyObject *val_o = PyNumber_Rshift(mv_o, sh_o);
    Py_DECREF(sh_o);
    if (val_o == NULL) {
        PyErr_Clear();
        return 0;
    }
    int v_neg = 0;
    int ok = mpmath_pylong_to_u128(val_o, &v_neg, out_val) && !v_neg;
    Py_DECREF(val_o);
    return ok;
}

static PyObject *
mpmath_c_mpf_cos_sin_full(PyFunctionObject *func, const _PyMpmathRaw *s,
                          Py_ssize_t prec, int rnd, int which)
{
    /* which: 1 = cos, 2 = sin */
    if (s->is_zero_man) {
        if (s->exp == 0) {
            return mpmath_get_special_tuple(which == 1 ? 1 : 0);
        }
        return mpmath_get_special_tuple(4); /* fnan */
    }
    Py_ssize_t mag = s->bc + s->exp;
    Py_ssize_t wp = prec + 10;
    if (prec > 80 || mag < -20 || mag > 10 || !s->fits_u128) {
        return NULL;
    }
    PyObject *globals = PyFunction_GET_GLOBALS((PyObject *)func);
    mp_u128 t_u128 = 0;
    int n_mod4 = 0;
    if (mag > 0) {
        Py_ssize_t wpmod = wp + mag + 20;
        mp_u128 pi2 = 0;
        if (!mpmath_get_constant_fixed_u128(globals, "pi_fixed", wpmod - 1, &pi2) || pi2 == 0) {
            return NULL;
        }
        mp_u128 pi4 = pi2 >> 1;
        Py_ssize_t offset = wpmod + s->exp;
        mp_u128 t_full = 0;
        if (offset >= 0) {
            if (s->bc + offset > 122) {
                return NULL;
            }
            t_full = s->man_u128 << offset;
        }
        else {
            if (-offset >= 126) {
                return NULL;
            }
            t_full = s->man_u128 >> (-offset);
        }
        mp_u128 n_q = t_full / pi2;
        mp_u128 y = t_full % pi2;
        mp_u128 small = (y > pi4) ? (pi2 - y) : y;
        if ((small >> (wp + mag - 10)) == 0) {
            return NULL;
        }
        n_mod4 = (int)(n_q & 3);
        t_u128 = y >> mag;
        wp = wpmod - mag;
    }
    else {
        wp += (-mag);
        if (wp > 110) {
            return NULL;
        }
        Py_ssize_t offset = s->exp + wp;
        if (offset >= 0) {
            if (s->bc + offset > 120) {
                return NULL;
            }
            t_u128 = s->man_u128 << offset;
        }
        else {
            if (-offset >= 126) {
                t_u128 = 0;
            }
            else {
                t_u128 = s->man_u128 >> (-offset);
            }
        }
        n_mod4 = 0;
    }
    PyObject *t_o = mpmath_pylong_from_u128(t_u128, 0);
    if (t_o == NULL) {
        return NULL;
    }
    PyObject *cs_tup = mpmath_c_cos_sin_basecase(func, t_o, wp);
    Py_DECREF(t_o);
    if (cs_tup == NULL) {
        return NULL;
    }
    int c_neg = 0, s_neg = 0;
    mp_u128 c_u = 0, s_u = 0;
    int ok = mpmath_pylong_to_u128(PyTuple_GET_ITEM(cs_tup, 0), &c_neg, &c_u) &&
             mpmath_pylong_to_u128(PyTuple_GET_ITEM(cs_tup, 1), &s_neg, &s_u);
    Py_DECREF(cs_tup);
    if (!ok) {
        return NULL;
    }
    mp_i128 c_v = c_neg ? -(mp_i128)c_u : (mp_i128)c_u;
    mp_i128 s_v = s_neg ? -(mp_i128)s_u : (mp_i128)s_u;
    if (n_mod4 == 1) {
        mp_i128 tmp = c_v;
        c_v = -s_v;
        s_v = tmp;
    }
    else if (n_mod4 == 2) {
        c_v = -c_v;
        s_v = -s_v;
    }
    else if (n_mod4 == 3) {
        mp_i128 tmp = c_v;
        c_v = s_v;
        s_v = -tmp;
    }
    if (s->sign) {
        s_v = -s_v;
    }
    mp_i128 target = (which == 1) ? c_v : s_v;
    int rsign = target < 0 ? 1 : 0;
    mp_u128 u_target = target < 0 ? (mp_u128)(-target) : (mp_u128)target;
    int bc = mpmath_bitcount_u128(u_target);
    return mpmath_normalize_u128(rsign, u_target, -wp, bc, prec, rnd);
}

static PyObject *
mpmath_c_mpf_log_full(PyFunctionObject *func, const _PyMpmathRaw *s,
                      Py_ssize_t prec, int rnd)
{
    if (s->is_zero_man || s->sign || !s->fits_u128 || prec > 80) {
        return NULL;
    }
    if (s->man_u128 == 1 && s->exp == 0) {
        return mpmath_get_special_tuple(0); /* fzero */
    }
    Py_ssize_t wp = prec + 20;
    if (s->man_u128 == 1) {
        return NULL;
    }
    Py_ssize_t mag = s->exp + s->bc;
    Py_ssize_t abs_mag = mag < 0 ? -mag : mag;
    if (abs_mag > 1000) {
        return NULL;
    }
    if (abs_mag <= 1) {
        int tsign = 1 - (int)abs_mag;
        mp_u128 tman = tsign
            ? (((mp_u128)1 << s->bc) - s->man_u128)
            : (s->man_u128 - ((mp_u128)1 << (s->bc - 1)));
        int tbc = mpmath_bitcount_u128(tman);
        Py_ssize_t cancellation = s->bc - tbc;
        if (cancellation > wp || cancellation > 30) {
            return NULL;
        }
        wp += cancellation;
    }
    if (wp > 110 || wp < s->bc) {
        return NULL;
    }
    mp_u128 x_shifted = s->man_u128 << (wp - s->bc);
    PyObject *x_o = mpmath_pylong_from_u128(x_shifted, 0);
    if (x_o == NULL) {
        return NULL;
    }
    PyObject *m_o = mpmath_c_log_taylor_cached(func, x_o, wp);
    Py_DECREF(x_o);
    if (m_o == NULL) {
        return NULL;
    }
    int m_neg = 0;
    mp_u128 m_u = 0;
    int ok = mpmath_pylong_to_u128(m_o, &m_neg, &m_u);
    Py_DECREF(m_o);
    if (!ok) {
        return NULL;
    }
    mp_i128 m_signed = m_neg ? -(mp_i128)m_u : (mp_i128)m_u;
    if (mag != 0) {
        PyObject *globals = PyFunction_GET_GLOBALS((PyObject *)func);
        mp_u128 ln2_u = 0;
        if (!mpmath_get_constant_fixed_u128(globals, "ln2_fixed", wp, &ln2_u)) {
            return NULL;
        }
        m_signed += (mp_i128)mag * (mp_i128)ln2_u;
    }
    int rsign = m_signed < 0 ? 1 : 0;
    mp_u128 u_res = m_signed < 0 ? (mp_u128)(-m_signed) : (mp_i128)m_signed;
    int bc = mpmath_bitcount_u128(u_res);
    return mpmath_normalize_u128(rsign, u_res, -wp, bc, prec, rnd);
}

static PyObject *
mpmath_c_mpf_sum(PyObject *xs_obj, Py_ssize_t prec, int rnd, int absolute)
{
    if (!PyList_CheckExact(xs_obj) || prec > 110) {
        return NULL;
    }
    Py_ssize_t n = PyList_GET_SIZE(xs_obj);
    Py_ssize_t max_extra_prec = (prec > 0) ? (prec * 2) : 1000000;
    mp_i128 acc_man = 0;
    Py_ssize_t acc_exp = 0;

    for (Py_ssize_t i = 0; i < n; i++) {
        PyObject *item = PyList_GET_ITEM(xs_obj, i);
        _PyMpmathRaw x;
        if (!mpmath_unpack_raw(item, &x)) {
            return NULL;
        }
        if (x.is_zero_man) {
            if (x.exp != 0) {
                return NULL; /* special value inf/nan */
            }
            continue;
        }
        if (!x.fits_u128 || x.bc > 118) {
            return NULL;
        }
        int xsign = (x.sign && !absolute) ? 1 : 0;
        mp_i128 xman = xsign ? -(mp_i128)x.man_u128 : (mp_i128)x.man_u128;
        Py_ssize_t delta = x.exp - acc_exp;
        if (x.exp >= acc_exp) {
            mp_u128 abs_acc = acc_man < 0 ? (mp_u128)(-acc_man) : (mp_u128)acc_man;
            int acc_bc = mpmath_bitcount_u128(abs_acc);
            if (delta > max_extra_prec && (acc_man == 0 || delta - acc_bc > max_extra_prec)) {
                acc_man = xman;
                acc_exp = x.exp;
            }
            else if (x.bc + delta <= 122) {
                acc_man += (xsign ? -((mp_i128)(x.man_u128 << delta)) : (mp_i128)(x.man_u128 << delta));
            }
            else {
                return NULL;
            }
        }
        else {
            delta = -delta;
            if (delta - x.bc > max_extra_prec) {
                if (acc_man == 0) {
                    acc_man = xman;
                    acc_exp = x.exp;
                }
            }
            else {
                mp_u128 abs_acc = acc_man < 0 ? (mp_u128)(-acc_man) : (mp_u128)acc_man;
                int acc_bc = mpmath_bitcount_u128(abs_acc);
                if (acc_bc + delta <= 122) {
                    mp_i128 sh_acc = (acc_man < 0)
                        ? -((mp_i128)(abs_acc << delta))
                        : (mp_i128)(abs_acc << delta);
                    acc_man = sh_acc + xman;
                    acc_exp = x.exp;
                }
                else {
                    return NULL;
                }
            }
        }
        mp_u128 cur_abs = acc_man < 0 ? (mp_u128)(-acc_man) : (mp_u128)acc_man;
        if (mpmath_bitcount_u128(cur_abs) > 122) {
            return NULL;
        }
    }
    if (acc_man == 0) {
        return mpmath_get_special_tuple(0);
    }
    int rsign = acc_man < 0 ? 1 : 0;
    mp_u128 u_acc = acc_man < 0 ? (mp_u128)(-acc_man) : (mp_u128)acc_man;
    int bc = mpmath_bitcount_u128(u_acc);
    if (prec <= 0) {
        if ((u_acc & 1) == 0) {
            int tz = mpmath_ctz_u128(u_acc);
            u_acc >>= tz;
            acc_exp += tz;
            bc -= tz;
        }
        return mpmath_make_4tuple_ssizet(rsign, mpmath_pylong_from_u128(u_acc, 0), acc_exp, bc);
    }
    return mpmath_normalize_u128(rsign, u_acc, acc_exp, bc, prec, rnd);
}

/* =========================================================================
 * Type & Function Verification Caches + Public Entry Points
 * ========================================================================= */

enum {
    MP_FN_NONE = 0,
    MP_FN_BITCOUNT = 1,
    MP_FN_NORMALIZE = 2,
    MP_FN_NORMALIZE1 = 3,
    MP_FN_FROM_MAN_EXP = 4,
    MP_FN_FROM_INT = 5,
    MP_FN_FROM_FLOAT = 6,
    MP_FN_MPF_ADD = 7,
    MP_FN_MPF_SUB = 8,
    MP_FN_MPF_MUL = 9,
    MP_FN_MPF_MUL_INT = 10,
    MP_FN_MPF_DIV = 11,
    MP_FN_MPF_RDIV_INT = 12,
    MP_FN_MPF_POS = 13,
    MP_FN_MPF_NEG = 14,
    MP_FN_MPF_ABS = 15,
    MP_FN_MPF_SIGN = 16,
    MP_FN_MPF_CMP = 17,
    MP_FN_MPF_EQ = 18,
    MP_FN_MPF_LT = 19,
    MP_FN_MPF_LE = 20,
    MP_FN_MPF_GT = 21,
    MP_FN_MPF_GE = 22,
    MP_FN_EXP_BASECASE = 23,
    MP_FN_EXP_FIXED = 24,
    MP_FN_COS_SIN_BASECASE = 25,
    MP_FN_ISQRT_SMALL = 26,
    MP_FN_ISQRT_FAST = 27,
    MP_FN_MPF_EXP = 28,
    MP_FN_WRAP_EXP = 29,
    MP_FN_LOG_TAYLOR_CACHED = 30,
    MP_FN_MPF_SUM = 31,
    MP_FN_MPF_COS = 32,
    MP_FN_MPF_SIN = 33,
    MP_FN_MPF_LOG = 34,
    MP_FN_WRAP_COS = 35,
    MP_FN_WRAP_SIN = 36,
    MP_FN_WRAP_LOG = 37,
};

typedef struct {
    PyFunctionObject *func;
    uint32_t version;
    int kind;
    PyTypeObject *ctx_mpf_type;
    PyFunctionObject *inner_mpf_f;
} _PyMpmathFnCacheEntry;

#define MP_FN_CACHE_SIZE 64
static _PyMpmathFnCacheEntry mp_fn_cache[MP_FN_CACHE_SIZE];

typedef struct {
    PyTypeObject *tp;
    uint32_t tp_version;
    PyObject *prec_rnd_list; /* borrowed _ctxdata[2] */
} _PyMpmathTypeCacheEntry;

static _PyMpmathTypeCacheEntry mp_type_cache[4];
static PyCodeObject *mp_orig_code_add = NULL;
static PyCodeObject *mp_orig_code_sub = NULL;
static PyCodeObject *mp_orig_code_rsub = NULL;
static PyCodeObject *mp_orig_code_mul = NULL;
static PyCodeObject *mp_orig_code_div = NULL;
static PyCodeObject *mp_orig_code_rdiv = NULL;
static PyCodeObject *mp_orig_code_neg = NULL;
static PyCodeObject *mp_orig_code_eq = NULL;
static PyCodeObject *mp_orig_code_ne = NULL;
static PyCodeObject *mp_orig_code_lt = NULL;
static PyCodeObject *mp_orig_code_le = NULL;
static PyCodeObject *mp_orig_code_gt = NULL;
static PyCodeObject *mp_orig_code_ge = NULL;

static int
mpmath_check_dunder_method(PyTypeObject *tp, const char *dunder_name,
                           const char *expected_co_name, PyCodeObject **saved_code)
{
    PyObject *name_o = PyUnicode_InternFromString(dunder_name);
    if (name_o == NULL) {
        PyErr_Clear();
        return 0;
    }
    PyObject *fn = _PyType_Lookup(tp, name_o);
    Py_DECREF(name_o);
    if (fn == NULL || !PyFunction_Check(fn)) {
        return 0;
    }
    PyFunctionObject *f = (PyFunctionObject *)fn;
    PyCodeObject *code = (PyCodeObject *)f->func_code;
    if (!PyUnicode_CheckExact(code->co_name) ||
        PyUnicode_CompareWithASCIIString(code->co_name, expected_co_name) != 0)
    {
        return 0;
    }
    if (!PyDict_CheckExact(f->func_globals)) {
        return 0;
    }
    PyObject *mod_name = PyDict_GetItemWithError(f->func_globals, &_Py_ID(__name__));
    if (mod_name == NULL || !PyUnicode_CheckExact(mod_name) ||
        PyUnicode_CompareWithASCIIString(mod_name, "mpmath.ctx_mp_python") != 0)
    {
        PyErr_Clear();
        return 0;
    }
    if (*saved_code == NULL) {
        *saved_code = code;
    }
    else if (*saved_code != code) {
        return 0;
    }
    return 1;
}

static inline int
mpmath_verify_mpf_type(PyTypeObject *tp, Py_ssize_t *out_prec, int *out_rnd)
{
    for (int i = 0; i < 4; i++) {
        if (mp_type_cache[i].tp == tp &&
            tp->tp_version_tag != 0 &&
            mp_type_cache[i].tp_version == tp->tp_version_tag)
        {
            PyObject *pr = mp_type_cache[i].prec_rnd_list;
            if (PyList_CheckExact(pr) && PyList_GET_SIZE(pr) == 2) {
                PyObject *p_o = PyList_GET_ITEM(pr, 0);
                PyObject *r_o = PyList_GET_ITEM(pr, 1);
                if (PyLong_CheckExact(p_o) && _PyLong_IsCompact((PyLongObject *)p_o)) {
                    Py_ssize_t prec = _PyLong_CompactValue((PyLongObject *)p_o);
                    int rnd = mpmath_parse_rnd(r_o);
                    if (prec >= 1 && rnd != 0) {
                        *out_prec = prec;
                        *out_rnd = rnd;
                        return 1;
                    }
                }
            }
            return 0;
        }
    }
    if (!(tp->tp_flags & Py_TPFLAGS_HEAPTYPE) ||
        tp->tp_basicsize != (Py_ssize_t)(sizeof(PyObject) + sizeof(PyObject *)) ||
        tp->tp_dictoffset != 0)
    {
        return 0;
    }
    if (!mpmath_ensure_strings()) {
        return 0;
    }
    PyObject *slot_descr = _PyType_Lookup(tp, mp_str_mpf_slot);
    if (slot_descr == NULL || !Py_IS_TYPE(slot_descr, &PyMemberDescr_Type)) {
        return 0;
    }
    if (((PyMemberDescrObject *)slot_descr)->d_member->offset != (Py_ssize_t)sizeof(PyObject)) {
        return 0;
    }
    PyObject *ctxdata = _PyType_Lookup(tp, mp_str_ctxdata);
    if (ctxdata == NULL || !PyList_CheckExact(ctxdata) || PyList_GET_SIZE(ctxdata) != 3) {
        return 0;
    }
    if (PyList_GET_ITEM(ctxdata, 0) != (PyObject *)tp) {
        return 0;
    }
    PyObject *pr = PyList_GET_ITEM(ctxdata, 2);
    if (!PyList_CheckExact(pr) || PyList_GET_SIZE(pr) != 2) {
        return 0;
    }
    if (!mpmath_check_dunder_method(tp, "__add__", "__add__", &mp_orig_code_add) ||
        !mpmath_check_dunder_method(tp, "__radd__", "__add__", &mp_orig_code_add) ||
        !mpmath_check_dunder_method(tp, "__sub__", "__sub__", &mp_orig_code_sub) ||
        !mpmath_check_dunder_method(tp, "__rsub__", "__rsub__", &mp_orig_code_rsub) ||
        !mpmath_check_dunder_method(tp, "__mul__", "__mul__", &mp_orig_code_mul) ||
        !mpmath_check_dunder_method(tp, "__rmul__", "__mul__", &mp_orig_code_mul) ||
        !mpmath_check_dunder_method(tp, "__truediv__", "__div__", &mp_orig_code_div) ||
        !mpmath_check_dunder_method(tp, "__rtruediv__", "__rdiv__", &mp_orig_code_rdiv) ||
        !mpmath_check_dunder_method(tp, "__neg__", "__neg__", &mp_orig_code_neg) ||
        !mpmath_check_dunder_method(tp, "__eq__", "__eq__", &mp_orig_code_eq) ||
        !mpmath_check_dunder_method(tp, "__ne__", "__ne__", &mp_orig_code_ne) ||
        !mpmath_check_dunder_method(tp, "__lt__", "__lt__", &mp_orig_code_lt) ||
        !mpmath_check_dunder_method(tp, "__le__", "__le__", &mp_orig_code_le) ||
        !mpmath_check_dunder_method(tp, "__gt__", "__gt__", &mp_orig_code_gt) ||
        !mpmath_check_dunder_method(tp, "__ge__", "__ge__", &mp_orig_code_ge))
    {
        return 0;
    }
    if (tp->tp_version_tag == 0) {
        return 0;
    }
    PyObject *p_o = PyList_GET_ITEM(pr, 0);
    PyObject *r_o = PyList_GET_ITEM(pr, 1);
    if (!PyLong_CheckExact(p_o) || !_PyLong_IsCompact((PyLongObject *)p_o)) {
        return 0;
    }
    Py_ssize_t prec = _PyLong_CompactValue((PyLongObject *)p_o);
    int rnd = mpmath_parse_rnd(r_o);
    if (prec < 1 || rnd == 0) {
        return 0;
    }
    int slot = ((uintptr_t)tp >> 4) & 3;
    mp_type_cache[slot].tp = tp;
    mp_type_cache[slot].tp_version = tp->tp_version_tag;
    mp_type_cache[slot].prec_rnd_list = pr;
    *out_prec = prec;
    *out_rnd = rnd;
    return 1;
}

static inline PyObject *
mpmath_get_mpf_slot(PyObject *obj)
{
    return *(PyObject **)((char *)obj + sizeof(PyObject));
}

static inline void
mpmath_set_mpf_slot(PyObject *obj, PyObject *tup_steal)
{
    PyObject **slot = (PyObject **)((char *)obj + sizeof(PyObject));
    PyObject *old = *slot;
    *slot = tup_steal;
    Py_XDECREF(old);
}

static inline PyObject *
mpmath_alloc_mpf(PyTypeObject *tp, PyObject *tup_steal)
{
    if (tup_steal == NULL) {
        return NULL;
    }
    PyObject *obj = PyBaseObject_Type.tp_alloc(tp, 0);
    if (obj == NULL) {
        Py_DECREF(tup_steal);
        return NULL;
    }
    *(PyObject **)((char *)obj + sizeof(PyObject)) = tup_steal;
    return obj;
}

static int
mpmath_classify_func(PyFunctionObject *func, PyTypeObject **out_ctx_mpf_type,
                     PyFunctionObject **out_inner_f)
{
    *out_ctx_mpf_type = NULL;
    *out_inner_f = NULL;
    uint32_t ver = func->func_version;
    if (ver == 0) {
        ver = _PyFunction_GetVersionForCurrentState(func);
    }
    size_t idx = ((uintptr_t)func >> 4) & (MP_FN_CACHE_SIZE - 1);
    if (mp_fn_cache[idx].func == func && mp_fn_cache[idx].version == ver && ver != 0) {
        *out_ctx_mpf_type = mp_fn_cache[idx].ctx_mpf_type;
        *out_inner_f = mp_fn_cache[idx].inner_mpf_f;
        return mp_fn_cache[idx].kind;
    }
    if (!PyDict_CheckExact(func->func_globals)) {
        return MP_FN_NONE;
    }
    PyObject *mod_name = PyDict_GetItemWithError(func->func_globals, &_Py_ID(__name__));
    if (mod_name == NULL || !PyUnicode_CheckExact(mod_name)) {
        PyErr_Clear();
        return MP_FN_NONE;
    }
    PyCodeObject *code = (PyCodeObject *)func->func_code;
    if (!PyUnicode_CheckExact(code->co_name)) {
        return MP_FN_NONE;
    }
    int kind = MP_FN_NONE;
    PyTypeObject *ctx_mpf_tp = NULL;
    PyFunctionObject *inner_f = NULL;

    if (PyUnicode_CompareWithASCIIString(mod_name, "mpmath.libmp.libmpf") == 0) {
        if (PyUnicode_CompareWithASCIIString(code->co_name, "_normalize") == 0) {
            kind = MP_FN_NORMALIZE;
        }
        else if (PyUnicode_CompareWithASCIIString(code->co_name, "_normalize1") == 0) {
            kind = MP_FN_NORMALIZE1;
        }
        else if (PyUnicode_CompareWithASCIIString(code->co_name, "from_man_exp") == 0) {
            kind = MP_FN_FROM_MAN_EXP;
        }
        else if (PyUnicode_CompareWithASCIIString(code->co_name, "from_int") == 0) {
            kind = MP_FN_FROM_INT;
        }
        else if (PyUnicode_CompareWithASCIIString(code->co_name, "from_float") == 0) {
            kind = MP_FN_FROM_FLOAT;
        }
        else if (PyUnicode_CompareWithASCIIString(code->co_name, "mpf_add") == 0) {
            kind = MP_FN_MPF_ADD;
        }
        else if (PyUnicode_CompareWithASCIIString(code->co_name, "mpf_sub") == 0) {
            kind = MP_FN_MPF_SUB;
        }
        else if (PyUnicode_CompareWithASCIIString(code->co_name, "mpf_sum") == 0) {
            kind = MP_FN_MPF_SUM;
        }
        else if (PyUnicode_CompareWithASCIIString(code->co_name, "python_mpf_mul") == 0) {
            kind = MP_FN_MPF_MUL;
        }
        else if (PyUnicode_CompareWithASCIIString(code->co_name, "python_mpf_mul_int") == 0) {
            kind = MP_FN_MPF_MUL_INT;
        }
        else if (PyUnicode_CompareWithASCIIString(code->co_name, "mpf_div") == 0) {
            kind = MP_FN_MPF_DIV;
        }
        else if (PyUnicode_CompareWithASCIIString(code->co_name, "mpf_rdiv_int") == 0) {
            kind = MP_FN_MPF_RDIV_INT;
        }
        else if (PyUnicode_CompareWithASCIIString(code->co_name, "mpf_pos") == 0) {
            kind = MP_FN_MPF_POS;
        }
        else if (PyUnicode_CompareWithASCIIString(code->co_name, "mpf_neg") == 0) {
            kind = MP_FN_MPF_NEG;
        }
        else if (PyUnicode_CompareWithASCIIString(code->co_name, "mpf_abs") == 0) {
            kind = MP_FN_MPF_ABS;
        }
        else if (PyUnicode_CompareWithASCIIString(code->co_name, "mpf_sign") == 0) {
            kind = MP_FN_MPF_SIGN;
        }
        else if (PyUnicode_CompareWithASCIIString(code->co_name, "mpf_cmp") == 0) {
            kind = MP_FN_MPF_CMP;
        }
        else if (PyUnicode_CompareWithASCIIString(code->co_name, "mpf_eq") == 0) {
            kind = MP_FN_MPF_EQ;
        }
        else if (PyUnicode_CompareWithASCIIString(code->co_name, "mpf_lt") == 0) {
            kind = MP_FN_MPF_LT;
        }
        else if (PyUnicode_CompareWithASCIIString(code->co_name, "mpf_le") == 0) {
            kind = MP_FN_MPF_LE;
        }
        else if (PyUnicode_CompareWithASCIIString(code->co_name, "mpf_gt") == 0) {
            kind = MP_FN_MPF_GT;
        }
        else if (PyUnicode_CompareWithASCIIString(code->co_name, "mpf_ge") == 0) {
            kind = MP_FN_MPF_GE;
        }
    }
    else if (PyUnicode_CompareWithASCIIString(mod_name, "mpmath.libmp.libintmath") == 0) {
        if (PyUnicode_CompareWithASCIIString(code->co_name, "python_bitcount") == 0) {
            kind = MP_FN_BITCOUNT;
        }
        else if (PyUnicode_CompareWithASCIIString(code->co_name, "isqrt_small_python") == 0) {
            kind = MP_FN_ISQRT_SMALL;
        }
        else if (PyUnicode_CompareWithASCIIString(code->co_name, "isqrt_fast_python") == 0) {
            kind = MP_FN_ISQRT_FAST;
        }
    }
    else if (PyUnicode_CompareWithASCIIString(mod_name, "mpmath.libmp.libelefun") == 0) {
        if (PyUnicode_CompareWithASCIIString(code->co_name, "exp_basecase") == 0) {
            kind = MP_FN_EXP_BASECASE;
        }
        else if (PyUnicode_CompareWithASCIIString(code->co_name, "exp_fixed") == 0) {
            kind = MP_FN_EXP_FIXED;
        }
        else if (PyUnicode_CompareWithASCIIString(code->co_name, "cos_sin_basecase") == 0) {
            kind = MP_FN_COS_SIN_BASECASE;
        }
        else if (PyUnicode_CompareWithASCIIString(code->co_name, "log_taylor_cached") == 0) {
            kind = MP_FN_LOG_TAYLOR_CACHED;
        }
        else if (PyUnicode_CompareWithASCIIString(code->co_name, "mpf_exp") == 0) {
            kind = MP_FN_MPF_EXP;
        }
        else if (PyUnicode_CompareWithASCIIString(code->co_name, "mpf_cos") == 0) {
            kind = MP_FN_MPF_COS;
        }
        else if (PyUnicode_CompareWithASCIIString(code->co_name, "mpf_sin") == 0) {
            kind = MP_FN_MPF_SIN;
        }
        else if (PyUnicode_CompareWithASCIIString(code->co_name, "mpf_log") == 0) {
            kind = MP_FN_MPF_LOG;
        }
    }
    else if (PyUnicode_CompareWithASCIIString(mod_name, "mpmath.ctx_mp_python") == 0) {
        if (PyUnicode_CompareWithASCIIString(code->co_name, "f") == 0 &&
            func->func_closure != NULL && PyTuple_CheckExact(func->func_closure))
        {
            Py_ssize_t ncells = PyTuple_GET_SIZE(func->func_closure);
            PyObject *found_ctx = NULL;
            int wrap_kind = MP_FN_NONE;
            for (Py_ssize_t i = 0; i < ncells; i++) {
                PyObject *cell = PyTuple_GET_ITEM(func->func_closure, i);
                if (!PyCell_Check(cell) || PyCell_GET(cell) == NULL) {
                    continue;
                }
                PyObject *val = PyCell_GET(cell);
                if (PyFunction_Check(val)) {
                    PyCodeObject *fc = (PyCodeObject *)((PyFunctionObject *)val)->func_code;
                    if (PyUnicode_CheckExact(fc->co_name)) {
                        if (PyUnicode_CompareWithASCIIString(fc->co_name, "mpf_exp") == 0) {
                            wrap_kind = MP_FN_WRAP_EXP;
                            inner_f = (PyFunctionObject *)val;
                        }
                        else if (PyUnicode_CompareWithASCIIString(fc->co_name, "mpf_cos") == 0) {
                            wrap_kind = MP_FN_WRAP_COS;
                            inner_f = (PyFunctionObject *)val;
                        }
                        else if (PyUnicode_CompareWithASCIIString(fc->co_name, "mpf_sin") == 0) {
                            wrap_kind = MP_FN_WRAP_SIN;
                            inner_f = (PyFunctionObject *)val;
                        }
                        else if (PyUnicode_CompareWithASCIIString(fc->co_name, "mpf_log") == 0) {
                            wrap_kind = MP_FN_WRAP_LOG;
                            inner_f = (PyFunctionObject *)val;
                        }
                    }
                }
                else if (mpmath_ensure_strings() && PyObject_HasAttr(val, mp_str_mpf)) {
                    found_ctx = val;
                }
            }
            if (wrap_kind != MP_FN_NONE && found_ctx != NULL) {
                PyObject *mpf_attr = PyObject_GetAttr(found_ctx, mp_str_mpf);
                if (mpf_attr != NULL && PyType_Check(mpf_attr)) {
                    ctx_mpf_tp = (PyTypeObject *)mpf_attr;
                    kind = wrap_kind;
                }
                Py_XDECREF(mpf_attr);
                PyErr_Clear();
            }
        }
    }

    if (ver != 0) {
        mp_fn_cache[idx].func = func;
        mp_fn_cache[idx].version = ver;
        mp_fn_cache[idx].kind = kind;
        mp_fn_cache[idx].ctx_mpf_type = ctx_mpf_tp;
        mp_fn_cache[idx].inner_mpf_f = inner_f;
    }
    *out_ctx_mpf_type = ctx_mpf_tp;
    *out_inner_f = inner_f;
    return kind;
}

int
_PyEval_IsMpmathFastCall(PyObject *func)
{
    if (func == NULL || !PyFunction_Check(func)) {
        return 0;
    }
    PyTypeObject *dummy = NULL;
    PyFunctionObject *dummy_f = NULL;
    return mpmath_classify_func((PyFunctionObject *)func, &dummy, &dummy_f) != MP_FN_NONE;
}

PyObject *
_PyEval_TryFastMpmathCall(PyObject *callable, PyObject *const *args,
                          Py_ssize_t total_args, int *handled)
{
    *handled = 0;
    if (!_Py_mpmath_opt_enabled || !PyFunction_Check(callable)) {
        return NULL;
    }
    PyFunctionObject *func = (PyFunctionObject *)callable;
    PyTypeObject *ctx_mpf_tp = NULL;
    PyFunctionObject *inner_f = NULL;
    int kind = mpmath_classify_func(func, &ctx_mpf_tp, &inner_f);
    if (kind == MP_FN_NONE) {
        return NULL;
    }

    switch (kind) {
        case MP_FN_BITCOUNT: {
            if (total_args != 1) {
                return NULL;
            }
            Py_ssize_t bc = mpmath_bitcount_pylong(args[0]);
            if (bc < 0) {
                return NULL;
            }
            *handled = 1;
            return PyLong_FromSsize_t(bc);
        }

        case MP_FN_ISQRT_SMALL:
        case MP_FN_ISQRT_FAST: {
            if (total_args != 1) {
                return NULL;
            }
            PyObject *res = mpmath_c_isqrt_fast(args[0], kind == MP_FN_ISQRT_FAST);
            if (res != NULL) {
                *handled = 1;
                return res;
            }
            return NULL;
        }

        case MP_FN_NORMALIZE:
        case MP_FN_NORMALIZE1: {
            if (total_args != 6) {
                return NULL;
            }
            if (!PyLong_Check(args[0]) || !PyLong_Check(args[1]) ||
                !PyLong_Check(args[2]) || !PyLong_Check(args[3]) ||
                !PyLong_Check(args[4]))
            {
                return NULL;
            }
            if (!_PyLong_IsCompact((PyLongObject *)args[0]) ||
                !_PyLong_IsCompact((PyLongObject *)args[2]) ||
                !_PyLong_IsCompact((PyLongObject *)args[3]) ||
                !_PyLong_IsCompact((PyLongObject *)args[4]))
            {
                return NULL;
            }
            Py_ssize_t sign = _PyLong_CompactValue((PyLongObject *)args[0]);
            Py_ssize_t exp = _PyLong_CompactValue((PyLongObject *)args[2]);
            Py_ssize_t bc = _PyLong_CompactValue((PyLongObject *)args[3]);
            Py_ssize_t prec = _PyLong_CompactValue((PyLongObject *)args[4]);
            int rnd = mpmath_parse_rnd(args[5]);
            if ((sign != 0 && sign != 1) || prec < 1 || rnd == 0 ||
                _PyLong_IsNegative((PyLongObject *)args[1]))
            {
                return NULL;
            }
            PyObject *res = mpmath_normalize_pylong(
                (int)sign, args[1], exp, bc, prec, rnd, kind == MP_FN_NORMALIZE1);
            if (res != NULL || PyErr_Occurred()) {
                *handled = 1;
                return res;
            }
            return NULL;
        }

        case MP_FN_FROM_MAN_EXP: {
            if (total_args < 2 || total_args > 4) {
                return NULL;
            }
            if (!PyLong_Check(args[0]) || !PyLong_Check(args[1]) ||
                !_PyLong_IsCompact((PyLongObject *)args[1]))
            {
                return NULL;
            }
            Py_ssize_t exp = _PyLong_CompactValue((PyLongObject *)args[1]);
            Py_ssize_t prec = 0;
            if (total_args >= 3 && args[2] != Py_None && args[2] != Py_False) {
                if (!PyLong_Check(args[2]) || !_PyLong_IsCompact((PyLongObject *)args[2])) {
                    return NULL;
                }
                prec = _PyLong_CompactValue((PyLongObject *)args[2]);
            }
            int rnd = 'd';
            if (total_args == 4) {
                rnd = mpmath_parse_rnd(args[3]);
                if (rnd == 0) {
                    return NULL;
                }
            }
            PyObject *res = mpmath_c_from_man_exp(args[0], exp, prec, rnd);
            if (res != NULL || PyErr_Occurred()) {
                *handled = 1;
                return res;
            }
            return NULL;
        }

        case MP_FN_FROM_INT: {
            if (total_args < 1 || total_args > 3 || !PyLong_Check(args[0])) {
                return NULL;
            }
            Py_ssize_t prec = 0;
            if (total_args >= 2 && args[1] != Py_None && args[1] != Py_False) {
                if (!PyLong_Check(args[1]) || !_PyLong_IsCompact((PyLongObject *)args[1])) {
                    return NULL;
                }
                prec = _PyLong_CompactValue((PyLongObject *)args[1]);
            }
            int rnd = 'd';
            if (total_args == 3) {
                rnd = mpmath_parse_rnd(args[2]);
                if (rnd == 0) {
                    return NULL;
                }
            }
            PyObject *res = mpmath_c_from_man_exp(args[0], 0, prec, rnd);
            if (res != NULL || PyErr_Occurred()) {
                *handled = 1;
                return res;
            }
            return NULL;
        }

        case MP_FN_FROM_FLOAT: {
            if (total_args < 1 || total_args > 3 || !PyFloat_Check(args[0])) {
                return NULL;
            }
            Py_ssize_t prec = 53;
            if (total_args >= 2 && args[1] != Py_None) {
                if (!PyLong_Check(args[1]) || !_PyLong_IsCompact((PyLongObject *)args[1])) {
                    return NULL;
                }
                prec = _PyLong_CompactValue((PyLongObject *)args[1]);
            }
            int rnd = 'd';
            if (total_args == 3) {
                rnd = mpmath_parse_rnd(args[2]);
                if (rnd == 0) {
                    return NULL;
                }
            }
            PyObject *res = mpmath_c_from_float(PyFloat_AS_DOUBLE(args[0]), prec, rnd);
            if (res != NULL || PyErr_Occurred()) {
                *handled = 1;
                return res;
            }
            return NULL;
        }

        case MP_FN_MPF_ADD:
        case MP_FN_MPF_SUB: {
            int max_args = (kind == MP_FN_MPF_ADD) ? 5 : 4;
            if (total_args < 2 || total_args > max_args) {
                return NULL;
            }
            _PyMpmathRaw s, t;
            if (!mpmath_unpack_raw(args[0], &s) || !mpmath_unpack_raw(args[1], &t)) {
                return NULL;
            }
            Py_ssize_t prec = 0;
            if (total_args >= 3 && args[2] != Py_None && args[2] != Py_False) {
                if (!PyLong_Check(args[2]) || !_PyLong_IsCompact((PyLongObject *)args[2])) {
                    return NULL;
                }
                prec = _PyLong_CompactValue((PyLongObject *)args[2]);
            }
            int rnd = 'd';
            if (total_args >= 4) {
                rnd = mpmath_parse_rnd(args[3]);
                if (rnd == 0) {
                    return NULL;
                }
            }
            int is_sub = (kind == MP_FN_MPF_SUB) ? 1 : 0;
            if (kind == MP_FN_MPF_ADD && total_args == 5) {
                int sub_flag = PyObject_IsTrue(args[4]);
                if (sub_flag < 0) {
                    return NULL;
                }
                is_sub = sub_flag;
            }
            PyObject *res = mpmath_c_mpf_add(&s, &t, prec, rnd, is_sub);
            if (res != NULL || PyErr_Occurred()) {
                *handled = 1;
                return res;
            }
            return NULL;
        }

        case MP_FN_MPF_MUL: {
            if (total_args < 2 || total_args > 4) {
                return NULL;
            }
            _PyMpmathRaw s, t;
            if (!mpmath_unpack_raw(args[0], &s) || !mpmath_unpack_raw(args[1], &t)) {
                return NULL;
            }
            Py_ssize_t prec = 0;
            if (total_args >= 3 && args[2] != Py_None && args[2] != Py_False) {
                if (!PyLong_Check(args[2]) || !_PyLong_IsCompact((PyLongObject *)args[2])) {
                    return NULL;
                }
                prec = _PyLong_CompactValue((PyLongObject *)args[2]);
            }
            int rnd = 'd';
            if (total_args == 4) {
                rnd = mpmath_parse_rnd(args[3]);
                if (rnd == 0) {
                    return NULL;
                }
            }
            PyObject *res = mpmath_c_mpf_mul(&s, &t, prec, rnd);
            if (res != NULL || PyErr_Occurred()) {
                *handled = 1;
                return res;
            }
            return NULL;
        }

        case MP_FN_MPF_MUL_INT: {
            if (total_args < 3 || total_args > 4) {
                return NULL;
            }
            _PyMpmathRaw s;
            if (!mpmath_unpack_raw(args[0], &s) || !PyLong_Check(args[1]) ||
                !PyLong_Check(args[2]) || !_PyLong_IsCompact((PyLongObject *)args[2]))
            {
                return NULL;
            }
            Py_ssize_t prec = _PyLong_CompactValue((PyLongObject *)args[2]);
            int rnd = 'd';
            if (total_args == 4) {
                rnd = mpmath_parse_rnd(args[3]);
                if (rnd == 0) {
                    return NULL;
                }
            }
            PyObject *res = mpmath_c_mpf_mul_int(&s, args[1], prec, rnd);
            if (res != NULL || PyErr_Occurred()) {
                *handled = 1;
                return res;
            }
            return NULL;
        }

        case MP_FN_MPF_DIV: {
            if (total_args < 3 || total_args > 4) {
                return NULL;
            }
            _PyMpmathRaw s, t;
            if (!mpmath_unpack_raw(args[0], &s) || !mpmath_unpack_raw(args[1], &t) ||
                !PyLong_Check(args[2]) || !_PyLong_IsCompact((PyLongObject *)args[2]))
            {
                return NULL;
            }
            Py_ssize_t prec = _PyLong_CompactValue((PyLongObject *)args[2]);
            int rnd = 'd';
            if (total_args == 4) {
                rnd = mpmath_parse_rnd(args[3]);
                if (rnd == 0) {
                    return NULL;
                }
            }
            PyObject *res = mpmath_c_mpf_div(&s, &t, prec, rnd);
            if (res != NULL || PyErr_Occurred()) {
                *handled = 1;
                return res;
            }
            return NULL;
        }

        case MP_FN_MPF_RDIV_INT: {
            if (total_args < 3 || total_args > 4) {
                return NULL;
            }
            _PyMpmathRaw t;
            if (!PyLong_Check(args[0]) || !mpmath_unpack_raw(args[1], &t) ||
                !PyLong_Check(args[2]) || !_PyLong_IsCompact((PyLongObject *)args[2]))
            {
                return NULL;
            }
            Py_ssize_t prec = _PyLong_CompactValue((PyLongObject *)args[2]);
            int rnd = 'd';
            if (total_args == 4) {
                rnd = mpmath_parse_rnd(args[3]);
                if (rnd == 0) {
                    return NULL;
                }
            }
            PyObject *res = mpmath_c_mpf_rdiv_int(args[0], &t, prec, rnd);
            if (res != NULL || PyErr_Occurred()) {
                *handled = 1;
                return res;
            }
            return NULL;
        }

        case MP_FN_MPF_POS:
        case MP_FN_MPF_NEG:
        case MP_FN_MPF_ABS: {
            if (total_args < 1 || total_args > 3) {
                return NULL;
            }
            _PyMpmathRaw s;
            if (!mpmath_unpack_raw(args[0], &s)) {
                return NULL;
            }
            Py_ssize_t prec = 0;
            if (total_args >= 2 && args[1] != Py_None && args[1] != Py_False) {
                if (!PyLong_Check(args[1]) || !_PyLong_IsCompact((PyLongObject *)args[1])) {
                    return NULL;
                }
                prec = _PyLong_CompactValue((PyLongObject *)args[1]);
            }
            int rnd = 'd';
            if (total_args == 3) {
                rnd = mpmath_parse_rnd(args[2]);
                if (rnd == 0) {
                    return NULL;
                }
            }
            PyObject *res = NULL;
            if (kind == MP_FN_MPF_POS) {
                res = mpmath_c_mpf_pos(&s, prec, rnd);
            }
            else if (kind == MP_FN_MPF_NEG) {
                res = mpmath_c_mpf_neg(&s, prec, rnd);
            }
            else {
                res = mpmath_c_mpf_abs(&s, prec, rnd);
            }
            if (res != NULL || PyErr_Occurred()) {
                *handled = 1;
                return res;
            }
            return NULL;
        }

        case MP_FN_MPF_SIGN: {
            if (total_args != 1) {
                return NULL;
            }
            _PyMpmathRaw s;
            if (!mpmath_unpack_raw(args[0], &s)) {
                return NULL;
            }
            *handled = 1;
            return _PyLong_GetSmallInt_internal(mpmath_raw_sign(&s));
        }

        case MP_FN_MPF_CMP:
        case MP_FN_MPF_EQ:
        case MP_FN_MPF_LT:
        case MP_FN_MPF_LE:
        case MP_FN_MPF_GT:
        case MP_FN_MPF_GE: {
            if (total_args != 2) {
                return NULL;
            }
            _PyMpmathRaw s, t;
            if (!mpmath_unpack_raw(args[0], &s) || !mpmath_unpack_raw(args[1], &t)) {
                return NULL;
            }
            if (kind == MP_FN_MPF_EQ) {
                *handled = 1;
                if (mpmath_raw_is_nan(&s) || mpmath_raw_is_nan(&t)) {
                    Py_RETURN_FALSE;
                }
                return PyBool_FromLong(mpmath_raw_equal_exact(&s, &t));
            }
            if (kind != MP_FN_MPF_CMP && (mpmath_raw_is_nan(&s) || mpmath_raw_is_nan(&t))) {
                *handled = 1;
                Py_RETURN_FALSE;
            }
            int cmp_val = 0;
            if (!mpmath_c_mpf_cmp(&s, &t, &cmp_val)) {
                return NULL;
            }
            *handled = 1;
            switch (kind) {
                case MP_FN_MPF_CMP: return _PyLong_GetSmallInt_internal(cmp_val);
                case MP_FN_MPF_LT:  return PyBool_FromLong(cmp_val < 0);
                case MP_FN_MPF_LE:  return PyBool_FromLong(cmp_val <= 0);
                case MP_FN_MPF_GT:  return PyBool_FromLong(cmp_val > 0);
                case MP_FN_MPF_GE:  return PyBool_FromLong(cmp_val >= 0);
                default:            return NULL;
            }
        }

        case MP_FN_EXP_BASECASE: {
            if (total_args != 2 || !PyLong_Check(args[0]) ||
                !PyLong_Check(args[1]) || !_PyLong_IsCompact((PyLongObject *)args[1]))
            {
                return NULL;
            }
            Py_ssize_t prec = _PyLong_CompactValue((PyLongObject *)args[1]);
            PyObject *res = mpmath_c_exp_basecase(args[0], prec);
            if (res != NULL) {
                *handled = 1;
                return res;
            }
            PyErr_Clear();
            return NULL;
        }

        case MP_FN_EXP_FIXED: {
            if (total_args != 3 || !PyLong_Check(args[0]) ||
                !PyLong_Check(args[1]) || !_PyLong_IsCompact((PyLongObject *)args[1]))
            {
                return NULL;
            }
            Py_ssize_t prec = _PyLong_CompactValue((PyLongObject *)args[1]);
            PyObject *res = mpmath_c_exp_fixed(args[0], prec, args[2]);
            if (res != NULL) {
                *handled = 1;
                return res;
            }
            PyErr_Clear();
            return NULL;
        }

        case MP_FN_COS_SIN_BASECASE: {
            if (total_args != 2 || !PyLong_Check(args[0]) ||
                !PyLong_Check(args[1]) || !_PyLong_IsCompact((PyLongObject *)args[1]))
            {
                return NULL;
            }
            Py_ssize_t prec = _PyLong_CompactValue((PyLongObject *)args[1]);
            PyObject *res = mpmath_c_cos_sin_basecase(func, args[0], prec);
            if (res != NULL) {
                *handled = 1;
                return res;
            }
            PyErr_Clear();
            return NULL;
        }

        case MP_FN_LOG_TAYLOR_CACHED: {
            if (total_args != 2 || !PyLong_Check(args[0]) ||
                !PyLong_Check(args[1]) || !_PyLong_IsCompact((PyLongObject *)args[1]))
            {
                return NULL;
            }
            Py_ssize_t prec = _PyLong_CompactValue((PyLongObject *)args[1]);
            PyObject *res = mpmath_c_log_taylor_cached(func, args[0], prec);
            if (res != NULL) {
                *handled = 1;
                return res;
            }
            PyErr_Clear();
            return NULL;
        }

        case MP_FN_MPF_EXP:
        case MP_FN_MPF_COS:
        case MP_FN_MPF_SIN:
        case MP_FN_MPF_LOG: {
            if (total_args < 2 || total_args > 3) {
                return NULL;
            }
            _PyMpmathRaw s;
            if (!mpmath_unpack_raw(args[0], &s) ||
                !PyLong_Check(args[1]) || !_PyLong_IsCompact((PyLongObject *)args[1]))
            {
                return NULL;
            }
            Py_ssize_t prec = _PyLong_CompactValue((PyLongObject *)args[1]);
            int rnd = 'd';
            if (total_args == 3) {
                rnd = mpmath_parse_rnd(args[2]);
                if (rnd == 0) {
                    return NULL;
                }
            }
            PyObject *res = NULL;
            if (kind == MP_FN_MPF_EXP) {
                res = mpmath_c_mpf_exp_full(&s, prec, rnd);
            }
            else if (kind == MP_FN_MPF_COS || kind == MP_FN_MPF_SIN) {
                res = mpmath_c_mpf_cos_sin_full(func, &s, prec, rnd, kind == MP_FN_MPF_COS ? 1 : 2);
            }
            else {
                res = mpmath_c_mpf_log_full(func, &s, prec, rnd);
            }
            if (res != NULL) {
                *handled = 1;
                return res;
            }
            PyErr_Clear();
            return NULL;
        }

        case MP_FN_MPF_SUM: {
            if (total_args < 1 || total_args > 4) {
                return NULL;
            }
            Py_ssize_t prec = 0;
            if (total_args >= 2 && args[1] != Py_None && args[1] != Py_False) {
                if (!PyLong_Check(args[1]) || !_PyLong_IsCompact((PyLongObject *)args[1])) {
                    return NULL;
                }
                prec = _PyLong_CompactValue((PyLongObject *)args[1]);
            }
            int rnd = 'd';
            if (total_args >= 3) {
                rnd = mpmath_parse_rnd(args[2]);
                if (rnd == 0) {
                    return NULL;
                }
            }
            int absolute = 0;
            if (total_args == 4) {
                int af = PyObject_IsTrue(args[3]);
                if (af < 0) {
                    return NULL;
                }
                absolute = af;
            }
            PyObject *res = mpmath_c_mpf_sum(args[0], prec, rnd, absolute);
            if (res != NULL) {
                *handled = 1;
                return res;
            }
            PyErr_Clear();
            return NULL;
        }

        case MP_FN_WRAP_EXP:
        case MP_FN_WRAP_COS:
        case MP_FN_WRAP_SIN:
        case MP_FN_WRAP_LOG: {
            if (total_args != 1 || ctx_mpf_tp == NULL || inner_f == NULL) {
                return NULL;
            }
            Py_ssize_t prec = 0;
            int rnd = 0;
            if (!mpmath_verify_mpf_type(ctx_mpf_tp, &prec, &rnd)) {
                return NULL;
            }
            PyObject *arg = args[0];
            _PyMpmathRaw s;
            PyObject *tmp_tup = NULL;
            if (Py_TYPE(arg) == ctx_mpf_tp) {
                PyObject *slot = mpmath_get_mpf_slot(arg);
                if (slot == NULL || !mpmath_unpack_raw(slot, &s)) {
                    return NULL;
                }
            }
            else if (PyLong_CheckExact(arg)) {
                tmp_tup = mpmath_c_from_man_exp(arg, 0, prec, rnd);
                if (tmp_tup == NULL || !mpmath_unpack_raw(tmp_tup, &s)) {
                    Py_XDECREF(tmp_tup);
                    PyErr_Clear();
                    return NULL;
                }
            }
            else if (PyFloat_CheckExact(arg)) {
                tmp_tup = mpmath_c_from_float(PyFloat_AS_DOUBLE(arg), prec, rnd);
                if (tmp_tup == NULL || !mpmath_unpack_raw(tmp_tup, &s)) {
                    Py_XDECREF(tmp_tup);
                    PyErr_Clear();
                    return NULL;
                }
            }
            else {
                return NULL;
            }
            PyObject *res_tup = NULL;
            if (kind == MP_FN_WRAP_EXP) {
                res_tup = mpmath_c_mpf_exp_full(&s, prec, rnd);
            }
            else if (kind == MP_FN_WRAP_COS || kind == MP_FN_WRAP_SIN) {
                res_tup = mpmath_c_mpf_cos_sin_full(
                    inner_f, &s, prec, rnd, kind == MP_FN_WRAP_COS ? 1 : 2);
            }
            else {
                res_tup = mpmath_c_mpf_log_full(inner_f, &s, prec, rnd);
            }
            Py_XDECREF(tmp_tup);
            if (res_tup != NULL) {
                PyObject *mpf_obj = mpmath_alloc_mpf(ctx_mpf_tp, res_tup);
                if (mpf_obj != NULL) {
                    *handled = 1;
                    return mpf_obj;
                }
            }
            PyErr_Clear();
            return NULL;
        }

        default:
            return NULL;
    }
}

/* Matrix helper: check if obj is an unpatched mpmath matrix instance */
static PyTypeObject *mp_cached_matrix_tp = NULL;
static uint32_t mp_cached_matrix_ver = 0;
static PyObject *mp_cached_matrix_zero = NULL;
static PyTypeObject *mp_cached_matrix_mpf_tp = NULL;

static int
mpmath_verify_matrix_obj(PyObject *obj, PyObject **out_data_dict,
                         Py_ssize_t *out_rows, Py_ssize_t *out_cols)
{
    PyTypeObject *tp = Py_TYPE(obj);
    if (tp != mp_cached_matrix_tp || tp->tp_version_tag == 0 ||
        tp->tp_version_tag != mp_cached_matrix_ver)
    {
        if (!(tp->tp_flags & Py_TPFLAGS_HEAPTYPE) ||
            strcmp(tp->tp_name, "matrix") != 0)
        {
            return 0;
        }
        if (!mpmath_ensure_strings()) {
            return 0;
        }
        PyObject *ctx = _PyType_Lookup(tp, mp_str_ctx);
        if (ctx == NULL) {
            return 0;
        }
        PyObject *zero_o = PyObject_GetAttr(ctx, mp_str_zero);
        PyObject *mpf_o = PyObject_GetAttr(ctx, mp_str_mpf);
        if (zero_o == NULL || mpf_o == NULL || !PyType_Check(mpf_o) ||
            Py_TYPE(zero_o) != (PyTypeObject *)mpf_o)
        {
            Py_XDECREF(zero_o);
            Py_XDECREF(mpf_o);
            PyErr_Clear();
            return 0;
        }
        Py_ssize_t dummy_p = 0;
        int dummy_r = 0;
        if (!mpmath_verify_mpf_type((PyTypeObject *)mpf_o, &dummy_p, &dummy_r)) {
            Py_DECREF(zero_o);
            Py_DECREF(mpf_o);
            return 0;
        }
        Py_XSETREF(mp_cached_matrix_zero, zero_o);
        mp_cached_matrix_mpf_tp = (PyTypeObject *)mpf_o;
        Py_DECREF(mpf_o);
        mp_cached_matrix_tp = tp;
        mp_cached_matrix_ver = tp->tp_version_tag;
    }
    PyObject *d_o = PyObject_GenericGetAttr(obj, mp_str_data);
    PyObject *r_o = PyObject_GenericGetAttr(obj, mp_str_rows);
    PyObject *c_o = PyObject_GenericGetAttr(obj, mp_str_cols);
    if (d_o == NULL || r_o == NULL || c_o == NULL ||
        !PyDict_CheckExact(d_o) ||
        !PyLong_CheckExact(r_o) || !_PyLong_IsCompact((PyLongObject *)r_o) ||
        !PyLong_CheckExact(c_o) || !_PyLong_IsCompact((PyLongObject *)c_o))
    {
        Py_XDECREF(d_o);
        Py_XDECREF(r_o);
        Py_XDECREF(c_o);
        PyErr_Clear();
        return 0;
    }
    *out_rows = _PyLong_CompactValue((PyLongObject *)r_o);
    *out_cols = _PyLong_CompactValue((PyLongObject *)c_o);
    *out_data_dict = d_o; /* new ref */
    Py_DECREF(r_o);
    Py_DECREF(c_o);
    return 1;
}

int
_PyEval_MpmathBinOpGuard(PyObject *lhs, PyObject *rhs, int oparg)
{
    if (oparg == NB_SUBSCR) {
        if (PyTuple_CheckExact(rhs) && PyTuple_GET_SIZE(rhs) == 2) {
            PyObject *i_o = PyTuple_GET_ITEM(rhs, 0);
            PyObject *j_o = PyTuple_GET_ITEM(rhs, 1);
            if (!PyLong_CheckExact(i_o) || !PyLong_CheckExact(j_o)) {
                return 0;
            }
        }
        else if (!PyLong_CheckExact(rhs)) {
            return 0;
        }
        PyObject *data_dict = NULL;
        Py_ssize_t rows = 0, cols = 0;
        if (!mpmath_verify_matrix_obj(lhs, &data_dict, &rows, &cols)) {
            return 0;
        }
        Py_DECREF(data_dict);
        if (PyLong_CheckExact(rhs) && rows != 1 && cols != 1) {
            return 0;
        }
        return 1;
    }
    if (oparg != NB_ADD && oparg != NB_INPLACE_ADD &&
        oparg != NB_SUBTRACT && oparg != NB_INPLACE_SUBTRACT &&
        oparg != NB_MULTIPLY && oparg != NB_INPLACE_MULTIPLY &&
        oparg != NB_TRUE_DIVIDE && oparg != NB_INPLACE_TRUE_DIVIDE)
    {
        return 0;
    }
    Py_ssize_t prec = 0;
    int rnd = 0;
    if (mpmath_verify_mpf_type(Py_TYPE(lhs), &prec, &rnd)) {
        if (Py_TYPE(rhs) == Py_TYPE(lhs) || PyLong_CheckExact(rhs) || PyFloat_CheckExact(rhs)) {
            return 1;
        }
        return 0;
    }
    if (mpmath_verify_mpf_type(Py_TYPE(rhs), &prec, &rnd)) {
        if (PyLong_CheckExact(lhs) || PyFloat_CheckExact(lhs)) {
            return 1;
        }
        return 0;
    }
    if ((oparg == NB_MULTIPLY || oparg == NB_INPLACE_MULTIPLY) &&
        Py_TYPE(lhs) == Py_TYPE(rhs))
    {
        PyObject *d1 = NULL, *d2 = NULL;
        Py_ssize_t r1 = 0, c1 = 0, r2 = 0, c2 = 0;
        if (mpmath_verify_matrix_obj(lhs, &d1, &r1, &c1)) {
            Py_DECREF(d1);
            if (mpmath_verify_matrix_obj(rhs, &d2, &r2, &c2)) {
                Py_DECREF(d2);
                return (c1 == r2 && r1 > 0 && c1 > 0 && c2 > 0 &&
                        r1 <= 32 && c1 <= 32 && c2 <= 32);
            }
        }
    }
    return 0;
}

static PyObject *
mpmath_c_matrix_mul(PyObject *lhs, PyObject *rhs)
{
    if (Py_TYPE(lhs) != Py_TYPE(rhs)) {
        return NULL;
    }
    PyObject *d1 = NULL, *d2 = NULL;
    Py_ssize_t r1 = 0, c1 = 0, r2 = 0, c2 = 0;
    if (!mpmath_verify_matrix_obj(lhs, &d1, &r1, &c1)) {
        return NULL;
    }
    if (!mpmath_verify_matrix_obj(rhs, &d2, &r2, &c2)) {
        Py_DECREF(d1);
        return NULL;
    }
    if (c1 != r2 || r1 <= 0 || c1 <= 0 || c2 <= 0 ||
        r1 > 32 || c1 > 32 || c2 > 32)
    {
        Py_DECREF(d1);
        Py_DECREF(d2);
        return NULL;
    }
    Py_ssize_t prec = 0;
    int rnd = 0;
    if (!mpmath_verify_mpf_type(mp_cached_matrix_mpf_tp, &prec, &rnd) || prec > 110) {
        Py_DECREF(d1);
        Py_DECREF(d2);
        return NULL;
    }
    /* Extract dense raw grids A[r1][c1] and B[r2][c2] */
    _PyMpmathRaw A[32][32];
    _PyMpmathRaw B[32][32];
    for (Py_ssize_t i = 0; i < r1; i++) {
        for (Py_ssize_t k = 0; k < c1; k++) {
            A[i][k].is_zero_man = 1;
        }
    }
    for (Py_ssize_t k = 0; k < r2; k++) {
        for (Py_ssize_t j = 0; j < c2; j++) {
            B[k][j].is_zero_man = 1;
        }
    }
    Py_ssize_t pos = 0;
    PyObject *key = NULL, *val = NULL;
    while (PyDict_Next(d1, &pos, &key, &val)) {
        if (!PyTuple_CheckExact(key) || PyTuple_GET_SIZE(key) != 2 ||
            Py_TYPE(val) != mp_cached_matrix_mpf_tp)
        {
            Py_DECREF(d1);
            Py_DECREF(d2);
            return NULL;
        }
        PyObject *io = PyTuple_GET_ITEM(key, 0);
        PyObject *ko = PyTuple_GET_ITEM(key, 1);
        if (!PyLong_CheckExact(io) || !_PyLong_IsCompact((PyLongObject *)io) ||
            !PyLong_CheckExact(ko) || !_PyLong_IsCompact((PyLongObject *)ko))
        {
            Py_DECREF(d1);
            Py_DECREF(d2);
            return NULL;
        }
        Py_ssize_t ii = _PyLong_CompactValue((PyLongObject *)io);
        Py_ssize_t kk = _PyLong_CompactValue((PyLongObject *)ko);
        if (ii < 0 || ii >= r1 || kk < 0 || kk >= c1) {
            Py_DECREF(d1);
            Py_DECREF(d2);
            return NULL;
        }
        PyObject *slot = mpmath_get_mpf_slot(val);
        if (slot == NULL || !mpmath_unpack_raw(slot, &A[ii][kk]) ||
            (A[ii][kk].is_zero_man && A[ii][kk].exp != 0) || !A[ii][kk].fits_u128 ||
            A[ii][kk].bc > 62)
        {
            Py_DECREF(d1);
            Py_DECREF(d2);
            return NULL;
        }
    }
    pos = 0;
    while (PyDict_Next(d2, &pos, &key, &val)) {
        if (!PyTuple_CheckExact(key) || PyTuple_GET_SIZE(key) != 2 ||
            Py_TYPE(val) != mp_cached_matrix_mpf_tp)
        {
            Py_DECREF(d1);
            Py_DECREF(d2);
            return NULL;
        }
        PyObject *ko = PyTuple_GET_ITEM(key, 0);
        PyObject *jo = PyTuple_GET_ITEM(key, 1);
        if (!PyLong_CheckExact(ko) || !_PyLong_IsCompact((PyLongObject *)ko) ||
            !PyLong_CheckExact(jo) || !_PyLong_IsCompact((PyLongObject *)jo))
        {
            Py_DECREF(d1);
            Py_DECREF(d2);
            return NULL;
        }
        Py_ssize_t kk = _PyLong_CompactValue((PyLongObject *)ko);
        Py_ssize_t jj = _PyLong_CompactValue((PyLongObject *)jo);
        if (kk < 0 || kk >= r2 || jj < 0 || jj >= c2) {
            Py_DECREF(d1);
            Py_DECREF(d2);
            return NULL;
        }
        PyObject *slot = mpmath_get_mpf_slot(val);
        if (slot == NULL || !mpmath_unpack_raw(slot, &B[kk][jj]) ||
            (B[kk][jj].is_zero_man && B[kk][jj].exp != 0) || !B[kk][jj].fits_u128 ||
            B[kk][jj].bc > 62)
        {
            Py_DECREF(d1);
            Py_DECREF(d2);
            return NULL;
        }
    }
    Py_DECREF(d1);
    Py_DECREF(d2);

    PyObject *out_data = PyDict_New();
    if (out_data == NULL) {
        return NULL;
    }
    Py_ssize_t max_extra_prec = prec * 2;
    for (Py_ssize_t i = 0; i < r1; i++) {
        for (Py_ssize_t j = 0; j < c2; j++) {
            mp_i128 acc_man = 0;
            Py_ssize_t acc_exp = 0;
            for (Py_ssize_t k = 0; k < c1; k++) {
                if (A[i][k].is_zero_man || B[k][j].is_zero_man) {
                    continue;
                }
                int xsign = A[i][k].sign ^ B[k][j].sign;
                mp_u128 xman_u = A[i][k].man_u128 * B[k][j].man_u128;
                int xbc = mpmath_bitcount_u128(xman_u);
                Py_ssize_t xexp = A[i][k].exp + B[k][j].exp;
                mp_i128 xman = xsign ? -(mp_i128)xman_u : (mp_i128)xman_u;

                Py_ssize_t delta = xexp - acc_exp;
                if (xexp >= acc_exp) {
                    mp_u128 abs_acc = acc_man < 0 ? (mp_u128)(-acc_man) : (mp_u128)acc_man;
                    int acc_bc = mpmath_bitcount_u128(abs_acc);
                    if (delta > max_extra_prec && (acc_man == 0 || delta - acc_bc > max_extra_prec)) {
                        acc_man = xman;
                        acc_exp = xexp;
                    }
                    else if (xbc + delta <= 124) {
                        acc_man += (xsign ? -((mp_i128)(xman_u << delta)) : (mp_i128)(xman_u << delta));
                    }
                    else {
                        Py_DECREF(out_data);
                        return NULL;
                    }
                }
                else {
                    delta = -delta;
                    if (delta - xbc > max_extra_prec) {
                        if (acc_man == 0) {
                            acc_man = xman;
                            acc_exp = xexp;
                        }
                    }
                    else {
                        mp_u128 abs_acc = acc_man < 0 ? (mp_u128)(-acc_man) : (mp_u128)acc_man;
                        int acc_bc = mpmath_bitcount_u128(abs_acc);
                        if (acc_bc + delta <= 124) {
                            mp_i128 sh_acc = (acc_man < 0)
                                ? -((mp_i128)(abs_acc << delta))
                                : (mp_i128)(abs_acc << delta);
                            acc_man = sh_acc + xman;
                            acc_exp = xexp;
                        }
                        else {
                            Py_DECREF(out_data);
                            return NULL;
                        }
                    }
                }
            }
            if (acc_man != 0) {
                int rsign = acc_man < 0 ? 1 : 0;
                mp_u128 u_acc = acc_man < 0 ? (mp_u128)(-acc_man) : (mp_u128)acc_man;
                int bc = mpmath_bitcount_u128(u_acc);
                PyObject *tup = mpmath_normalize_u128(rsign, u_acc, acc_exp, bc, prec, rnd);
                PyObject *mpf_val = mpmath_alloc_mpf(mp_cached_matrix_mpf_tp, tup);
                PyObject *ij_key = PyTuple_Pack(2, mpmath_small_int((int)i), mpmath_small_int((int)j));
                if (mpf_val == NULL || ij_key == NULL ||
                    PyDict_SetItem(out_data, ij_key, mpf_val) < 0)
                {
                    Py_XDECREF(mpf_val);
                    Py_XDECREF(ij_key);
                    Py_DECREF(out_data);
                    return NULL;
                }
                Py_DECREF(mpf_val);
                Py_DECREF(ij_key);
            }
        }
    }
    PyTypeObject *mat_tp = Py_TYPE(lhs);
    PyObject *new_mat = PyBaseObject_Type.tp_alloc(mat_tp, 0);
    if (new_mat == NULL) {
        Py_DECREF(out_data);
        return NULL;
    }
    PyObject *r_o = PyLong_FromSsize_t(r1);
    PyObject *c_o = PyLong_FromSsize_t(c2);
    if (r_o == NULL || c_o == NULL ||
        PyObject_GenericSetAttr(new_mat, mp_str_data, out_data) < 0 ||
        PyObject_GenericSetAttr(new_mat, mp_str_rows, r_o) < 0 ||
        PyObject_GenericSetAttr(new_mat, mp_str_cols, c_o) < 0 ||
        PyObject_GenericSetAttr(new_mat, mp_str_LU, Py_None) < 0)
    {
        Py_XDECREF(r_o);
        Py_XDECREF(c_o);
        Py_DECREF(out_data);
        Py_DECREF(new_mat);
        return NULL;
    }
    Py_DECREF(r_o);
    Py_DECREF(c_o);
    Py_DECREF(out_data);
    return new_mat;
}

PyObject *
_PyEval_TryFastMpmathBinOpInPlace(PyObject *lhs, PyObject *rhs, int oparg,
                                  int can_reuse_lhs, int can_reuse_rhs, int *reused_side)
{
    *reused_side = 0;
    if (!_Py_mpmath_opt_enabled) {
        return NULL;
    }
    if (oparg == NB_SUBSCR) {
        PyObject *data_dict = NULL;
        Py_ssize_t rows = 0, cols = 0;
        if (!mpmath_verify_matrix_obj(lhs, &data_dict, &rows, &cols)) {
            return NULL;
        }
        Py_ssize_t i_idx = -1, j_idx = -1;
        PyObject *lookup_key = NULL;
        PyObject *tmp_key = NULL;
        if (PyTuple_CheckExact(rhs) && PyTuple_GET_SIZE(rhs) == 2) {
            PyObject *i_o = PyTuple_GET_ITEM(rhs, 0);
            PyObject *j_o = PyTuple_GET_ITEM(rhs, 1);
            if (!PyLong_CheckExact(i_o) || !_PyLong_IsCompact((PyLongObject *)i_o) ||
                !PyLong_CheckExact(j_o) || !_PyLong_IsCompact((PyLongObject *)j_o))
            {
                Py_DECREF(data_dict);
                return NULL;
            }
            i_idx = _PyLong_CompactValue((PyLongObject *)i_o);
            j_idx = _PyLong_CompactValue((PyLongObject *)j_o);
            lookup_key = rhs;
        }
        else if (PyLong_CheckExact(rhs) && _PyLong_IsCompact((PyLongObject *)rhs)) {
            Py_ssize_t k_idx = _PyLong_CompactValue((PyLongObject *)rhs);
            if (rows == 1) {
                i_idx = 0;
                j_idx = k_idx;
                tmp_key = PyTuple_Pack(2, mpmath_small_int(0), rhs);
            }
            else if (cols == 1) {
                i_idx = k_idx;
                j_idx = 0;
                tmp_key = PyTuple_Pack(2, rhs, mpmath_small_int(0));
            }
            if (tmp_key == NULL) {
                Py_DECREF(data_dict);
                return NULL;
            }
            lookup_key = tmp_key;
        }
        else {
            Py_DECREF(data_dict);
            return NULL;
        }
        if (i_idx < 0 || i_idx >= rows || j_idx < 0 || j_idx >= cols) {
            Py_XDECREF(tmp_key);
            Py_DECREF(data_dict);
            return NULL;
        }
        PyObject *val = PyDict_GetItemWithError(data_dict, lookup_key);
        Py_XDECREF(tmp_key);
        Py_DECREF(data_dict);
        if (val != NULL) {
            return Py_NewRef(val);
        }
        if (PyErr_Occurred()) {
            return NULL;
        }
        return Py_NewRef(mp_cached_matrix_zero);
    }

    if (oparg != NB_ADD && oparg != NB_INPLACE_ADD &&
        oparg != NB_SUBTRACT && oparg != NB_INPLACE_SUBTRACT &&
        oparg != NB_MULTIPLY && oparg != NB_INPLACE_MULTIPLY &&
        oparg != NB_TRUE_DIVIDE && oparg != NB_INPLACE_TRUE_DIVIDE)
    {
        return NULL;
    }

    PyTypeObject *mpf_tp = NULL;
    Py_ssize_t prec = 0;
    int rnd = 0;
    int lhs_is_mpf = mpmath_verify_mpf_type(Py_TYPE(lhs), &prec, &rnd);
    int rhs_is_mpf = 0;

    if (lhs_is_mpf) {
        mpf_tp = Py_TYPE(lhs);
        if (Py_TYPE(rhs) == mpf_tp) {
            rhs_is_mpf = 1;
        }
        else if (!PyLong_CheckExact(rhs) && !PyFloat_CheckExact(rhs)) {
            return NULL;
        }
    }
    else if ((PyLong_CheckExact(lhs) || PyFloat_CheckExact(lhs)) &&
             mpmath_verify_mpf_type(Py_TYPE(rhs), &prec, &rnd))
    {
        rhs_is_mpf = 1;
        mpf_tp = Py_TYPE(rhs);
    }
    else if ((oparg == NB_MULTIPLY || oparg == NB_INPLACE_MULTIPLY) &&
             Py_TYPE(lhs) == Py_TYPE(rhs))
    {
        return mpmath_c_matrix_mul(lhs, rhs);
    }
    else {
        return NULL;
    }

    _PyMpmathRaw s, t;
    PyObject *s_tmp = NULL;
    PyObject *t_tmp = NULL;
    PyObject *res_tup = NULL;

    if (lhs_is_mpf) {
        PyObject *s_slot = mpmath_get_mpf_slot(lhs);
        if (s_slot == NULL || !mpmath_unpack_raw(s_slot, &s)) {
            return NULL;
        }
        if (rhs_is_mpf) {
            PyObject *t_slot = mpmath_get_mpf_slot(rhs);
            if (t_slot == NULL || !mpmath_unpack_raw(t_slot, &t)) {
                return NULL;
            }
        }
        else if (PyLong_CheckExact(rhs)) {
            if (oparg == NB_MULTIPLY || oparg == NB_INPLACE_MULTIPLY) {
                res_tup = mpmath_c_mpf_mul_int(&s, rhs, prec, rnd);
                goto wrap_result;
            }
            t_tmp = mpmath_c_from_man_exp(rhs, 0, 0, 'd');
            if (t_tmp == NULL || !mpmath_unpack_raw(t_tmp, &t)) {
                Py_XDECREF(t_tmp);
                return NULL;
            }
        }
        else {
            t_tmp = mpmath_c_from_float(PyFloat_AS_DOUBLE(rhs), 53, 'd');
            if (t_tmp == NULL || !mpmath_unpack_raw(t_tmp, &t)) {
                Py_XDECREF(t_tmp);
                return NULL;
            }
        }
    }
    else {
        /* lhs is int or float, rhs is mpf */
        PyObject *t_slot = mpmath_get_mpf_slot(rhs);
        if (t_slot == NULL || !mpmath_unpack_raw(t_slot, &t)) {
            return NULL;
        }
        if (PyLong_CheckExact(lhs)) {
            if (oparg == NB_MULTIPLY || oparg == NB_INPLACE_MULTIPLY) {
                res_tup = mpmath_c_mpf_mul_int(&t, lhs, prec, rnd);
                goto wrap_result;
            }
            if (oparg == NB_TRUE_DIVIDE || oparg == NB_INPLACE_TRUE_DIVIDE) {
                res_tup = mpmath_c_mpf_rdiv_int(lhs, &t, prec, rnd);
                goto wrap_result;
            }
            s_tmp = mpmath_c_from_man_exp(lhs, 0, 0, 'd');
            if (s_tmp == NULL || !mpmath_unpack_raw(s_tmp, &s)) {
                Py_XDECREF(s_tmp);
                return NULL;
            }
        }
        else {
            s_tmp = mpmath_c_from_float(PyFloat_AS_DOUBLE(lhs), 53, 'd');
            if (s_tmp == NULL || !mpmath_unpack_raw(s_tmp, &s)) {
                Py_XDECREF(s_tmp);
                return NULL;
            }
        }
    }

    switch (oparg) {
        case NB_ADD:
        case NB_INPLACE_ADD:
            res_tup = mpmath_c_mpf_add(&s, &t, prec, rnd, 0);
            break;
        case NB_SUBTRACT:
        case NB_INPLACE_SUBTRACT:
            res_tup = mpmath_c_mpf_add(&s, &t, prec, rnd, 1);
            break;
        case NB_MULTIPLY:
        case NB_INPLACE_MULTIPLY:
            res_tup = mpmath_c_mpf_mul(&s, &t, prec, rnd);
            break;
        case NB_TRUE_DIVIDE:
        case NB_INPLACE_TRUE_DIVIDE:
            res_tup = mpmath_c_mpf_div(&s, &t, prec, rnd);
            break;
        default:
            break;
    }

wrap_result:
    Py_XDECREF(s_tmp);
    Py_XDECREF(t_tmp);
    if (res_tup == NULL) {
        return NULL;
    }
    if (lhs_is_mpf && can_reuse_lhs) {
        mpmath_set_mpf_slot(lhs, res_tup);
        *reused_side = 1;
        return lhs;
    }
    if (rhs_is_mpf && can_reuse_rhs) {
        mpmath_set_mpf_slot(rhs, res_tup);
        *reused_side = 2;
        return rhs;
    }
    return mpmath_alloc_mpf(mpf_tp, res_tup);
}

PyObject *
_PyEval_TryFastMpmathBinOp(PyObject *lhs, PyObject *rhs, int oparg)
{
    int reused = 0;
    return _PyEval_TryFastMpmathBinOpInPlace(lhs, rhs, oparg, 0, 0, &reused);
}

int
_PyEval_TryFastMpmathMatrixSetItem(PyObject *container_o, PyObject *sub_o, PyObject *v_o)
{
    if (!_Py_mpmath_opt_enabled) {
        return 0;
    }
    PyObject *data_dict = NULL;
    Py_ssize_t rows = 0, cols = 0;
    if (!mpmath_verify_matrix_obj(container_o, &data_dict, &rows, &cols)) {
        return 0;
    }
    if (Py_TYPE(v_o) != mp_cached_matrix_mpf_tp) {
        Py_DECREF(data_dict);
        return 0;
    }
    Py_ssize_t i_idx = -1, j_idx = -1;
    PyObject *lookup_key = NULL;
    PyObject *tmp_key = NULL;
    if (PyTuple_CheckExact(sub_o) && PyTuple_GET_SIZE(sub_o) == 2) {
        PyObject *i_o = PyTuple_GET_ITEM(sub_o, 0);
        PyObject *j_o = PyTuple_GET_ITEM(sub_o, 1);
        if (!PyLong_CheckExact(i_o) || !_PyLong_IsCompact((PyLongObject *)i_o) ||
            !PyLong_CheckExact(j_o) || !_PyLong_IsCompact((PyLongObject *)j_o))
        {
            Py_DECREF(data_dict);
            return 0;
        }
        i_idx = _PyLong_CompactValue((PyLongObject *)i_o);
        j_idx = _PyLong_CompactValue((PyLongObject *)j_o);
        lookup_key = sub_o;
    }
    else if (PyLong_CheckExact(sub_o) && _PyLong_IsCompact((PyLongObject *)sub_o)) {
        Py_ssize_t k_idx = _PyLong_CompactValue((PyLongObject *)sub_o);
        if (rows == 1) {
            i_idx = 0;
            j_idx = k_idx;
            tmp_key = PyTuple_Pack(2, mpmath_small_int(0), sub_o);
        }
        else if (cols == 1) {
            i_idx = k_idx;
            j_idx = 0;
            tmp_key = PyTuple_Pack(2, sub_o, mpmath_small_int(0));
        }
        if (tmp_key == NULL) {
            Py_DECREF(data_dict);
            return 0;
        }
        lookup_key = tmp_key;
    }
    else {
        Py_DECREF(data_dict);
        return 0;
    }
    if (i_idx < 0 || i_idx >= rows || j_idx < 0 || j_idx >= cols) {
        Py_XDECREF(tmp_key);
        Py_DECREF(data_dict);
        return 0;
    }
    PyObject *slot = mpmath_get_mpf_slot(v_o);
    _PyMpmathRaw r;
    if (slot == NULL || !mpmath_unpack_raw(slot, &r)) {
        Py_XDECREF(tmp_key);
        Py_DECREF(data_dict);
        return 0;
    }
    int rc = 0;
    if (!mpmath_raw_is_zero(&r)) {
        rc = PyDict_SetItem(data_dict, lookup_key, v_o);
    }
    else {
        rc = PyDict_DelItem(data_dict, lookup_key);
        if (rc < 0 && PyErr_ExceptionMatches(PyExc_KeyError)) {
            PyErr_Clear();
            rc = 0;
        }
    }
    Py_XDECREF(tmp_key);
    Py_DECREF(data_dict);
    if (rc < 0) {
        PyErr_Clear();
        return 0;
    }
    /* Clear _LU cache if non-None */
    PyObject *lu = PyObject_GenericGetAttr(container_o, mp_str_LU);
    if (lu != NULL) {
        if (lu != Py_None) {
            PyObject_GenericSetAttr(container_o, mp_str_LU, Py_None);
        }
        Py_DECREF(lu);
    }
    PyErr_Clear();
    return 1;
}

PyObject *
_PyEval_TryFastMpmathUnaryNeg(PyObject *self, int can_reuse)
{
    if (!_Py_mpmath_opt_enabled) {
        return NULL;
    }
    Py_ssize_t prec = 0;
    int rnd = 0;
    if (!mpmath_verify_mpf_type(Py_TYPE(self), &prec, &rnd)) {
        return NULL;
    }
    PyObject *slot = mpmath_get_mpf_slot(self);
    _PyMpmathRaw s;
    if (slot == NULL || !mpmath_unpack_raw(slot, &s)) {
        return NULL;
    }
    PyObject *res_tup = mpmath_c_mpf_neg(&s, prec, rnd);
    if (res_tup == NULL) {
        return NULL;
    }
    if (can_reuse) {
        mpmath_set_mpf_slot(self, res_tup);
        return self;
    }
    return mpmath_alloc_mpf(Py_TYPE(self), res_tup);
}

PyObject *
_PyEval_TryFastMpmathCompare(PyObject *lhs, PyObject *rhs, int op)
{
    if (!_Py_mpmath_opt_enabled) {
        return NULL;
    }
    Py_ssize_t prec = 0;
    int rnd = 0;
    int lhs_is_mpf = mpmath_verify_mpf_type(Py_TYPE(lhs), &prec, &rnd);
    int rhs_is_mpf = 0;

    if (lhs_is_mpf) {
        if (Py_TYPE(rhs) == Py_TYPE(lhs)) {
            rhs_is_mpf = 1;
        }
        else if (!PyLong_CheckExact(rhs) && !PyFloat_CheckExact(rhs)) {
            return NULL;
        }
    }
    else if ((PyLong_CheckExact(lhs) || PyFloat_CheckExact(lhs)) &&
             mpmath_verify_mpf_type(Py_TYPE(rhs), &prec, &rnd))
    {
        rhs_is_mpf = 1;
    }
    else {
        return NULL;
    }

    _PyMpmathRaw s, t;
    PyObject *s_tmp = NULL;
    PyObject *t_tmp = NULL;

    if (lhs_is_mpf) {
        PyObject *s_slot = mpmath_get_mpf_slot(lhs);
        if (s_slot == NULL || !mpmath_unpack_raw(s_slot, &s)) {
            return NULL;
        }
        if (rhs_is_mpf) {
            PyObject *t_slot = mpmath_get_mpf_slot(rhs);
            if (t_slot == NULL || !mpmath_unpack_raw(t_slot, &t)) {
                return NULL;
            }
        }
        else if (PyLong_CheckExact(rhs)) {
            t_tmp = mpmath_c_from_man_exp(rhs, 0, 0, 'd');
            if (t_tmp == NULL || !mpmath_unpack_raw(t_tmp, &t)) {
                Py_XDECREF(t_tmp);
                return NULL;
            }
        }
        else {
            t_tmp = mpmath_c_from_float(PyFloat_AS_DOUBLE(rhs), 53, 'd');
            if (t_tmp == NULL || !mpmath_unpack_raw(t_tmp, &t)) {
                Py_XDECREF(t_tmp);
                return NULL;
            }
        }
    }
    else {
        PyObject *t_slot = mpmath_get_mpf_slot(rhs);
        if (t_slot == NULL || !mpmath_unpack_raw(t_slot, &t)) {
            return NULL;
        }
        if (PyLong_CheckExact(lhs)) {
            s_tmp = mpmath_c_from_man_exp(lhs, 0, 0, 'd');
            if (s_tmp == NULL || !mpmath_unpack_raw(s_tmp, &s)) {
                Py_XDECREF(s_tmp);
                return NULL;
            }
        }
        else {
            s_tmp = mpmath_c_from_float(PyFloat_AS_DOUBLE(lhs), 53, 'd');
            if (s_tmp == NULL || !mpmath_unpack_raw(s_tmp, &s)) {
                Py_XDECREF(s_tmp);
                return NULL;
            }
        }
    }

    if (op == Py_EQ || op == Py_NE) {
        int eq = 0;
        if (!mpmath_raw_is_nan(&s) && !mpmath_raw_is_nan(&t)) {
            eq = mpmath_raw_equal_exact(&s, &t);
        }
        Py_XDECREF(s_tmp);
        Py_XDECREF(t_tmp);
        return PyBool_FromLong((op == Py_EQ) ? eq : !eq);
    }

    if (mpmath_raw_is_nan(&s) || mpmath_raw_is_nan(&t)) {
        Py_XDECREF(s_tmp);
        Py_XDECREF(t_tmp);
        Py_RETURN_FALSE;
    }

    int cmp_val = 0;
    int ok = mpmath_c_mpf_cmp(&s, &t, &cmp_val);
    Py_XDECREF(s_tmp);
    Py_XDECREF(t_tmp);
    if (!ok) {
        return NULL;
    }
    switch (op) {
        case Py_LT: return PyBool_FromLong(cmp_val < 0);
        case Py_LE: return PyBool_FromLong(cmp_val <= 0);
        case Py_GT: return PyBool_FromLong(cmp_val > 0);
        case Py_GE: return PyBool_FromLong(cmp_val >= 0);
        default:    return NULL;
    }
}

/* =========================================================================
 * Ecosystem #4: Template Compilation & High-Throughput String Rendering
 *               (jinja2 3.1.6 & markupsafe)
 * ========================================================================= */

int _Py_jinja_opt_enabled = 1;

enum {
    JINJA_FN_NONE = 0,
    JINJA_FN_MARKUPSAFE_ESCAPE = 1,
    JINJA_FN_MARKUPSAFE_ESCAPE_INNER = 2,
    JINJA_FN_MARKUPSAFE_SOFT_STR = 3,
    JINJA_FN_ENV_GETATTR = 4,
    JINJA_FN_ENV_GETITEM = 5,
    JINJA_FN_CTX_RESOLVE_OR_MISSING = 6,
    JINJA_FN_FILTER_UPPER = 7,
    JINJA_FN_FILTER_LOWER = 8,
    JINJA_FN_FILTER_DEFAULT = 9,
};

typedef struct {
    PyFunctionObject *func;
    uint32_t version;
    int kind;
    PyObject *aux_obj;
} _PyJinjaFnCacheEntry;

#define JINJA_FN_CACHE_SIZE 32
static _PyJinjaFnCacheEntry jj_fn_cache[JINJA_FN_CACHE_SIZE];

static PyObject *jj_str_Markup = NULL;
static PyObject *jj_str___html__ = NULL;
static PyObject *jj_str__escape_inner = NULL;
static PyObject *jj_str_soft_str = NULL;
static PyObject *jj_str_Undefined = NULL;
static PyObject *jj_str_missing = NULL;
static PyObject *jj_str_vars = NULL;
static PyObject *jj_str_parent = NULL;
static PyObject *jj_str_index = NULL;
static PyObject *jj_str_index0 = NULL;
static PyObject *jj_str_first = NULL;
static PyObject *jj_str__after = NULL;
static PyObject *jj_str__current = NULL;
static PyObject *jj_str__before = NULL;
static PyObject *jj_str__iterator = NULL;
static PyObject *jj_str_upper = NULL;
static PyObject *jj_str_lower = NULL;

static int
jinja_ensure_strings(void)
{
    if (jj_str_lower != NULL) {
        return 1;
    }
#define JJ_INTERN(var, s) \
    if ((var) == NULL) { \
        (var) = PyUnicode_InternFromString(s); \
        if ((var) == NULL) { \
            PyErr_Clear(); \
            return 0; \
        } \
    }
    JJ_INTERN(jj_str_Markup, "Markup");
    JJ_INTERN(jj_str___html__, "__html__");
    JJ_INTERN(jj_str__escape_inner, "_escape_inner");
    JJ_INTERN(jj_str_soft_str, "soft_str");
    JJ_INTERN(jj_str_Undefined, "Undefined");
    JJ_INTERN(jj_str_missing, "missing");
    JJ_INTERN(jj_str_vars, "vars");
    JJ_INTERN(jj_str_parent, "parent");
    JJ_INTERN(jj_str_index, "index");
    JJ_INTERN(jj_str_index0, "index0");
    JJ_INTERN(jj_str_first, "first");
    JJ_INTERN(jj_str__after, "_after");
    JJ_INTERN(jj_str__current, "_current");
    JJ_INTERN(jj_str__before, "_before");
    JJ_INTERN(jj_str__iterator, "_iterator");
    JJ_INTERN(jj_str_upper, "upper");
    JJ_INTERN(jj_str_lower, "lower");
#undef JJ_INTERN
    return 1;
}

static PyTypeObject *jj_cached_markup_tp = NULL;
static uint32_t jj_cached_markup_ver = 0;

static inline int
jinja_verify_markup_type(PyObject *markup_o)
{
    if (markup_o == NULL) {
        return 0;
    }
    if (markup_o == (PyObject *)jj_cached_markup_tp &&
        jj_cached_markup_tp->tp_version_tag != 0 &&
        jj_cached_markup_tp->tp_version_tag == jj_cached_markup_ver)
    {
        return 1;
    }
    if (!PyType_Check(markup_o)) {
        return 0;
    }
    PyTypeObject *tp = (PyTypeObject *)markup_o;
    if (!PyType_IsSubtype(tp, &PyUnicode_Type) ||
        tp->tp_basicsize != PyUnicode_Type.tp_basicsize ||
        tp->tp_itemsize != 0 ||
        tp->tp_dictoffset != 0)
    {
        return 0;
    }
    if (!jinja_ensure_strings()) {
        return 0;
    }
    PyObject *html_fn = _PyType_Lookup(tp, jj_str___html__);
    if (html_fn == NULL || !PyFunction_Check(html_fn)) {
        return 0;
    }
    PyCodeObject *html_co = (PyCodeObject *)((PyFunctionObject *)html_fn)->func_code;
    if (html_co->co_argcount != 1 || Py_SIZE(html_co) != 4) {
        return 0;
    }
    PyObject *new_fn = PyObject_GetAttr(markup_o, &_Py_ID(__new__));
    if (new_fn == NULL || !PyFunction_Check(new_fn)) {
        Py_XDECREF(new_fn);
        PyErr_Clear();
        return 0;
    }
    PyCodeObject *new_co = (PyCodeObject *)((PyFunctionObject *)new_fn)->func_code;
    int ok = (new_co->co_argcount == 4 && Py_SIZE(new_co) == 72);
    Py_DECREF(new_fn);
    if (!ok) {
        return 0;
    }
    if (tp->tp_version_tag != 0) {
        jj_cached_markup_tp = tp;
        jj_cached_markup_ver = tp->tp_version_tag;
    }
    return 1;
}

static PyObject *
jinja_alloc_markup_buffer(PyTypeObject *markup_tp, Py_ssize_t out_len,
                          int kind, int is_ascii, void **out_data)
{
    if (out_len > (PY_SSIZE_T_MAX / kind - 1)) {
        PyErr_NoMemory();
        return NULL;
    }
    PyObject *self = markup_tp->tp_alloc(markup_tp, 0);
    if (self == NULL) {
        return NULL;
    }
    void *data = PyMem_Malloc((size_t)(out_len + 1) * (size_t)kind);
    if (data == NULL) {
        Py_DECREF(self);
        PyErr_NoMemory();
        return NULL;
    }
    PyASCIIObject *ascii_obj = _PyASCIIObject_CAST(self);
    PyCompactUnicodeObject *compact_obj = _PyCompactUnicodeObject_CAST(self);
    PyUnicodeObject *unicode_obj = _PyUnicodeObject_CAST(self);
    ascii_obj->length = out_len;
    ascii_obj->hash = -1;
    ascii_obj->state.interned = 0;
    ascii_obj->state.kind = (unsigned int)kind;
    ascii_obj->state.compact = 0;
    ascii_obj->state.ascii = (unsigned int)is_ascii;
    ascii_obj->state.statically_allocated = 0;
    unicode_obj->data.any = data;
    if (is_ascii) {
        compact_obj->utf8_length = out_len;
        compact_obj->utf8 = (char *)data;
    }
    else {
        compact_obj->utf8_length = 0;
        compact_obj->utf8 = NULL;
    }
    *out_data = data;
    return self;
}

/* Escape a PyUnicodeObject `s` (&, <, >, ', ").
 * If `markup_tp` is NULL, returns a `str` (`&PyUnicode_Type`).
 * If `markup_tp` is non-NULL, returns an instance of `markup_tp` (`Markup`).
 */
static PyObject *
jinja_escape_unicode(PyObject *s, PyTypeObject *markup_tp)
{
    assert(PyUnicode_Check(s));
    Py_ssize_t len = PyUnicode_GET_LENGTH(s);
    int kind = PyUnicode_KIND(s);
    int is_ascii = PyUnicode_IS_ASCII(s);
    const void *src = PyUnicode_DATA(s);
    Py_ssize_t extra = 0;

    if (kind == PyUnicode_1BYTE_KIND) {
        const Py_UCS1 *p = (const Py_UCS1 *)src;
        for (Py_ssize_t i = 0; i < len; i++) {
            Py_UCS1 c = p[i];
            if (c <= '>') {
                if (c == '&' || c == '\'' || c == '"') {
                    extra += 4;
                }
                else if (c == '<' || c == '>') {
                    extra += 3;
                }
            }
        }
    }
    else if (kind == PyUnicode_2BYTE_KIND) {
        const Py_UCS2 *p = (const Py_UCS2 *)src;
        for (Py_ssize_t i = 0; i < len; i++) {
            Py_UCS2 c = p[i];
            if (c <= '>') {
                if (c == '&' || c == '\'' || c == '"') {
                    extra += 4;
                }
                else if (c == '<' || c == '>') {
                    extra += 3;
                }
            }
        }
    }
    else {
        const Py_UCS4 *p = (const Py_UCS4 *)src;
        for (Py_ssize_t i = 0; i < len; i++) {
            Py_UCS4 c = p[i];
            if (c <= '>') {
                if (c == '&' || c == '\'' || c == '"') {
                    extra += 4;
                }
                else if (c == '<' || c == '>') {
                    extra += 3;
                }
            }
        }
    }

    if (extra == 0) {
        if (markup_tp == NULL) {
            if (PyUnicode_CheckExact(s)) {
                return Py_NewRef(s);
            }
            Py_UCS4 maxchar = is_ascii ? 127 : (kind == PyUnicode_1BYTE_KIND ? 255 :
                              (kind == PyUnicode_2BYTE_KIND ? 65535 : 0x10ffff));
            PyObject *res = PyUnicode_New(len, maxchar);
            if (res == NULL) {
                return NULL;
            }
            memcpy(PyUnicode_DATA(res), src, (size_t)len * (size_t)kind);
            return res;
        }
        void *dst = NULL;
        PyObject *res = jinja_alloc_markup_buffer(markup_tp, len, kind, is_ascii, &dst);
        if (res == NULL) {
            return NULL;
        }
        memcpy(dst, src, (size_t)(len + 1) * (size_t)kind);
        _PyASCIIObject_CAST(res)->hash = _PyASCIIObject_CAST(s)->hash;
        return res;
    }

    if (len > PY_SSIZE_T_MAX - extra) {
        PyErr_NoMemory();
        return NULL;
    }
    Py_ssize_t out_len = len + extra;
    PyObject *res = NULL;
    void *dst = NULL;

    if (markup_tp == NULL) {
        Py_UCS4 maxchar = is_ascii ? 127 : (kind == PyUnicode_1BYTE_KIND ? 255 :
                          (kind == PyUnicode_2BYTE_KIND ? 65535 : 0x10ffff));
        res = PyUnicode_New(out_len, maxchar);
        if (res == NULL) {
            return NULL;
        }
        dst = PyUnicode_DATA(res);
    }
    else {
        res = jinja_alloc_markup_buffer(markup_tp, out_len, kind, is_ascii, &dst);
        if (res == NULL) {
            return NULL;
        }
    }

    if (kind == PyUnicode_1BYTE_KIND) {
        const Py_UCS1 *p = (const Py_UCS1 *)src;
        Py_UCS1 *q = (Py_UCS1 *)dst;
        for (Py_ssize_t i = 0; i < len; i++) {
            Py_UCS1 c = p[i];
            if (c <= '>') {
                if (c == '&') {
                    memcpy(q, "&amp;", 5);
                    q += 5;
                    continue;
                }
                if (c == '<') {
                    memcpy(q, "&lt;", 4);
                    q += 4;
                    continue;
                }
                if (c == '>') {
                    memcpy(q, "&gt;", 4);
                    q += 4;
                    continue;
                }
                if (c == '\'') {
                    memcpy(q, "&#39;", 5);
                    q += 5;
                    continue;
                }
                if (c == '"') {
                    memcpy(q, "&#34;", 5);
                    q += 5;
                    continue;
                }
            }
            *q++ = c;
        }
        if (markup_tp != NULL) {
            *q = 0;
        }
    }
    else if (kind == PyUnicode_2BYTE_KIND) {
        const Py_UCS2 *p = (const Py_UCS2 *)src;
        Py_UCS2 *q = (Py_UCS2 *)dst;
        for (Py_ssize_t i = 0; i < len; i++) {
            Py_UCS2 c = p[i];
            if (c <= '>') {
                if (c == '&') {
                    q[0] = '&'; q[1] = 'a'; q[2] = 'm'; q[3] = 'p'; q[4] = ';';
                    q += 5;
                    continue;
                }
                if (c == '<') {
                    q[0] = '&'; q[1] = 'l'; q[2] = 't'; q[3] = ';';
                    q += 4;
                    continue;
                }
                if (c == '>') {
                    q[0] = '&'; q[1] = 'g'; q[2] = 't'; q[3] = ';';
                    q += 4;
                    continue;
                }
                if (c == '\'') {
                    q[0] = '&'; q[1] = '#'; q[2] = '3'; q[3] = '9'; q[4] = ';';
                    q += 5;
                    continue;
                }
                if (c == '"') {
                    q[0] = '&'; q[1] = '#'; q[2] = '3'; q[3] = '4'; q[4] = ';';
                    q += 5;
                    continue;
                }
            }
            *q++ = c;
        }
        if (markup_tp != NULL) {
            *q = 0;
        }
    }
    else {
        const Py_UCS4 *p = (const Py_UCS4 *)src;
        Py_UCS4 *q = (Py_UCS4 *)dst;
        for (Py_ssize_t i = 0; i < len; i++) {
            Py_UCS4 c = p[i];
            if (c <= '>') {
                if (c == '&') {
                    q[0] = '&'; q[1] = 'a'; q[2] = 'm'; q[3] = 'p'; q[4] = ';';
                    q += 5;
                    continue;
                }
                if (c == '<') {
                    q[0] = '&'; q[1] = 'l'; q[2] = 't'; q[3] = ';';
                    q += 4;
                    continue;
                }
                if (c == '>') {
                    q[0] = '&'; q[1] = 'g'; q[2] = 't'; q[3] = ';';
                    q += 4;
                    continue;
                }
                if (c == '\'') {
                    q[0] = '&'; q[1] = '#'; q[2] = '3'; q[3] = '9'; q[4] = ';';
                    q += 5;
                    continue;
                }
                if (c == '"') {
                    q[0] = '&'; q[1] = '#'; q[2] = '3'; q[3] = '4'; q[4] = ';';
                    q += 5;
                    continue;
                }
            }
            *q++ = c;
        }
        if (markup_tp != NULL) {
            *q = 0;
        }
    }
    return res;
}

static PyTypeObject *jj_cached_loop_tp = NULL;
static uint32_t jj_cached_loop_ver = 0;
static PyObject *jj_cached_loop_missing = NULL;
static Py_ssize_t jj_loop_idx_iter = -1;
static Py_ssize_t jj_loop_idx_index0 = -1;
static Py_ssize_t jj_loop_idx_after = -1;
static Py_ssize_t jj_loop_idx_current = -1;
static Py_ssize_t jj_loop_idx_before = -1;

static PyTypeObject *jj_cached_ctx_tp = NULL;
static uint32_t jj_cached_ctx_ver = 0;
static Py_ssize_t jj_ctx_idx_vars = -1;
static Py_ssize_t jj_ctx_idx_parent = -1;

static inline int
jinja_verify_loop_context_type(PyTypeObject *tp, PyObject **out_missing)
{
    if (tp == jj_cached_loop_tp &&
        tp->tp_version_tag != 0 &&
        tp->tp_version_tag == jj_cached_loop_ver &&
        jj_cached_loop_missing != NULL)
    {
        *out_missing = jj_cached_loop_missing;
        return 1;
    }
    if (!(tp->tp_flags & Py_TPFLAGS_HEAPTYPE) ||
        strcmp(tp->tp_name, "LoopContext") != 0)
    {
        return 0;
    }
    if (!jinja_ensure_strings()) {
        return 0;
    }
    PyObject *next_fn = _PyType_Lookup(tp, &_Py_ID(__next__));
    if (next_fn == NULL || !PyFunction_Check(next_fn)) {
        return 0;
    }
    PyFunctionObject *f = (PyFunctionObject *)next_fn;
    PyCodeObject *code = (PyCodeObject *)f->func_code;
    if (code->co_argcount != 1 || Py_SIZE(code) != 118 ||
        !PyUnicode_CheckExact(code->co_qualname) ||
        PyUnicode_CompareWithASCIIString(code->co_qualname, "LoopContext.__next__") != 0 ||
        !PyDict_CheckExact(f->func_globals))
    {
        return 0;
    }
    PyObject *mod_name = PyDict_GetItemWithError(f->func_globals, &_Py_ID(__name__));
    if (mod_name == NULL || !PyUnicode_CheckExact(mod_name) ||
        PyUnicode_CompareWithASCIIString(mod_name, "jinja2.runtime") != 0)
    {
        PyErr_Clear();
        return 0;
    }
    PyObject *missing = PyDict_GetItemWithError(f->func_globals, jj_str_missing);
    if (missing == NULL) {
        PyErr_Clear();
        return 0;
    }
    PyObject *idx_prop = _PyType_Lookup(tp, jj_str_index);
    PyObject *first_prop = _PyType_Lookup(tp, jj_str_first);
    if (idx_prop == NULL || !Py_IS_TYPE(idx_prop, &PyProperty_Type) ||
        first_prop == NULL || !Py_IS_TYPE(first_prop, &PyProperty_Type))
    {
        return 0;
    }
    if (tp->tp_flags & Py_TPFLAGS_INLINE_VALUES) {
        PyDictKeysObject *keys = ((PyHeapTypeObject *)tp)->ht_cached_keys;
        if (keys != NULL) {
            jj_loop_idx_iter = _PyDictKeys_StringLookupSplit(keys, jj_str__iterator);
            jj_loop_idx_index0 = _PyDictKeys_StringLookupSplit(keys, jj_str_index0);
            jj_loop_idx_after = _PyDictKeys_StringLookupSplit(keys, jj_str__after);
            jj_loop_idx_current = _PyDictKeys_StringLookupSplit(keys, jj_str__current);
            jj_loop_idx_before = _PyDictKeys_StringLookupSplit(keys, jj_str__before);
        }
    }
    if (tp->tp_version_tag != 0) {
        jj_cached_loop_tp = tp;
        jj_cached_loop_ver = tp->tp_version_tag;
        jj_cached_loop_missing = missing;
    }
    *out_missing = missing;
    return 1;
}

static int
jinja_classify_func(PyFunctionObject *func, PyObject **out_aux)
{
    *out_aux = NULL;
    uint32_t ver = func->func_version;
    if (ver == 0) {
        ver = _PyFunction_GetVersionForCurrentState(func);
    }
    size_t idx = ((uintptr_t)func >> 4) & (JINJA_FN_CACHE_SIZE - 1);
    if (jj_fn_cache[idx].func == func && jj_fn_cache[idx].version == ver && ver != 0) {
        *out_aux = jj_fn_cache[idx].aux_obj;
        return jj_fn_cache[idx].kind;
    }
    if (!PyDict_CheckExact(func->func_globals)) {
        return JINJA_FN_NONE;
    }
    PyObject *mod_name = PyDict_GetItemWithError(func->func_globals, &_Py_ID(__name__));
    if (mod_name == NULL || !PyUnicode_CheckExact(mod_name)) {
        PyErr_Clear();
        return JINJA_FN_NONE;
    }
    PyCodeObject *code = (PyCodeObject *)func->func_code;
    if (!PyUnicode_CheckExact(code->co_qualname)) {
        return JINJA_FN_NONE;
    }
    if (!jinja_ensure_strings()) {
        return JINJA_FN_NONE;
    }
    int kind = JINJA_FN_NONE;
    PyObject *aux = NULL;

    if (PyUnicode_CompareWithASCIIString(mod_name, "markupsafe") == 0) {
        if (code->co_argcount == 1 && Py_SIZE(code) == 113 &&
            PyUnicode_CompareWithASCIIString(code->co_qualname, "escape") == 0)
        {
            PyObject *markup_o = PyDict_GetItemWithError(func->func_globals, jj_str_Markup);
            PyObject *esc_in_o = PyDict_GetItemWithError(func->func_globals, jj_str__escape_inner);
            if (jinja_verify_markup_type(markup_o) &&
                esc_in_o != NULL && PyFunction_Check(esc_in_o) &&
                Py_SIZE((PyCodeObject *)((PyFunctionObject *)esc_in_o)->func_code) == 84)
            {
                kind = JINJA_FN_MARKUPSAFE_ESCAPE;
                aux = markup_o;
            }
            PyErr_Clear();
        }
        else if (code->co_argcount == 1 && Py_SIZE(code) == 37 &&
                 PyUnicode_CompareWithASCIIString(code->co_qualname, "soft_str") == 0)
        {
            kind = JINJA_FN_MARKUPSAFE_SOFT_STR;
        }
    }
    else if (PyUnicode_CompareWithASCIIString(mod_name, "markupsafe._native") == 0) {
        if (code->co_argcount == 1 && Py_SIZE(code) == 84 &&
            PyUnicode_CompareWithASCIIString(code->co_qualname, "_escape_inner") == 0)
        {
            kind = JINJA_FN_MARKUPSAFE_ESCAPE_INNER;
        }
    }
    else if (PyUnicode_CompareWithASCIIString(mod_name, "jinja2.environment") == 0) {
        if (code->co_argcount == 3 && Py_SIZE(code) == 86 &&
            PyUnicode_CompareWithASCIIString(code->co_qualname, "Environment.getattr") == 0)
        {
            kind = JINJA_FN_ENV_GETATTR;
        }
        else if (code->co_argcount == 3 && Py_SIZE(code) == 139 &&
                 PyUnicode_CompareWithASCIIString(code->co_qualname, "Environment.getitem") == 0)
        {
            kind = JINJA_FN_ENV_GETITEM;
        }
    }
    else if (PyUnicode_CompareWithASCIIString(mod_name, "jinja2.runtime") == 0) {
        if (code->co_argcount == 2 && Py_SIZE(code) == 78 &&
            PyUnicode_CompareWithASCIIString(code->co_qualname, "Context.resolve_or_missing") == 0)
        {
            PyObject *missing = PyDict_GetItemWithError(func->func_globals, jj_str_missing);
            if (missing != NULL) {
                kind = JINJA_FN_CTX_RESOLVE_OR_MISSING;
                aux = missing;
            }
            PyErr_Clear();
        }
    }
    else if (PyUnicode_CompareWithASCIIString(mod_name, "jinja2.filters") == 0) {
        if (code->co_argcount == 1 && Py_SIZE(code) == 27) {
            PyObject *soft_fn = PyDict_GetItemWithError(func->func_globals, jj_str_soft_str);
            if (soft_fn != NULL && PyFunction_Check(soft_fn) &&
                Py_SIZE((PyCodeObject *)((PyFunctionObject *)soft_fn)->func_code) == 37)
            {
                if (PyUnicode_CompareWithASCIIString(code->co_qualname, "do_upper") == 0) {
                    kind = JINJA_FN_FILTER_UPPER;
                }
                else if (PyUnicode_CompareWithASCIIString(code->co_qualname, "do_lower") == 0) {
                    kind = JINJA_FN_FILTER_LOWER;
                }
            }
            PyErr_Clear();
        }
        else if (code->co_argcount == 3 && Py_SIZE(code) == 44 &&
                 PyUnicode_CompareWithASCIIString(code->co_qualname, "do_default") == 0)
        {
            PyObject *undef_tp = PyDict_GetItemWithError(func->func_globals, jj_str_Undefined);
            if (undef_tp != NULL && PyType_Check(undef_tp)) {
                kind = JINJA_FN_FILTER_DEFAULT;
                aux = undef_tp;
            }
            PyErr_Clear();
        }
    }

    if (ver != 0) {
        jj_fn_cache[idx].func = func;
        jj_fn_cache[idx].version = ver;
        jj_fn_cache[idx].kind = kind;
        jj_fn_cache[idx].aux_obj = aux;
    }
    *out_aux = aux;
    return kind;
}

int
_PyEval_IsJinjaFastCall(PyObject *func)
{
    if (func == NULL || !PyFunction_Check(func)) {
        return 0;
    }
    PyObject *dummy = NULL;
    return jinja_classify_func((PyFunctionObject *)func, &dummy) != JINJA_FN_NONE;
}

PyObject *
_PyEval_TryFastJinjaIterNext(PyObject *self, int *handled)
{
    *handled = 0;
    if (!_Py_jinja_opt_enabled) {
        return NULL;
    }
    PyObject *missing = NULL;
    PyTypeObject *tp = Py_TYPE(self);
    if (!jinja_verify_loop_context_type(tp, &missing)) {
        return NULL;
    }

    /* Ultra-fast inline-values path when _after is not set and inline slots are active */
    if ((tp->tp_flags & Py_TPFLAGS_INLINE_VALUES) &&
        _PyObject_GetManagedDict(self) == NULL &&
        _PyObject_InlineValues(self)->valid &&
        jj_loop_idx_iter >= 0 && jj_loop_idx_index0 >= 0 &&
        jj_loop_idx_current >= 0 && jj_loop_idx_before >= 0)
    {
        PyDictValues *vals = _PyObject_InlineValues(self);
        PyObject *after_v = (jj_loop_idx_after >= 0) ? vals->values[jj_loop_idx_after] : NULL;
        PyObject *iter_v = vals->values[jj_loop_idx_iter];
        PyObject *idx0_v = vals->values[jj_loop_idx_index0];
        PyObject *cur_v = vals->values[jj_loop_idx_current];
        PyObject *bef_v = vals->values[jj_loop_idx_before];

        if ((after_v == NULL || after_v == missing) &&
            iter_v != NULL && idx0_v != NULL && cur_v != NULL && bef_v != NULL &&
            _PyLong_CheckExactAndCompact(idx0_v))
        {
            iternextfunc iternext = Py_TYPE(iter_v)->tp_iternext;
            if (iternext != NULL) {
                Py_INCREF(iter_v);
                PyObject *rv = (*iternext)(iter_v);
                Py_DECREF(iter_v);
                if (rv == NULL) {
                    if (PyErr_Occurred() && PyErr_ExceptionMatches(PyExc_StopIteration)) {
                        PyErr_Clear();
                    }
                    *handled = 1;
                    return NULL;
                }
                if (_PyObject_GetManagedDict(self) == NULL &&
                    _PyObject_InlineValues(self)->valid &&
                    vals->values[jj_loop_idx_index0] != NULL &&
                    vals->values[jj_loop_idx_current] != NULL &&
                    vals->values[jj_loop_idx_before] != NULL)
                {
                    PyObject *old_idx0 = vals->values[jj_loop_idx_index0];
                    Py_ssize_t next_i = _PyLong_CompactValue((PyLongObject *)old_idx0) + 1;
                    PyObject *new_idx0 = PyLong_FromSsize_t(next_i);
                    if (new_idx0 == NULL) {
                        Py_DECREF(rv);
                        *handled = 1;
                        return NULL;
                    }
                    vals->values[jj_loop_idx_index0] = new_idx0;
                    Py_DECREF(old_idx0);

                    PyObject *old_bef = vals->values[jj_loop_idx_before];
                    PyObject *old_cur = vals->values[jj_loop_idx_current];
                    vals->values[jj_loop_idx_before] = old_cur; /* steals old_cur ref */
                    Py_DECREF(old_bef);
                    vals->values[jj_loop_idx_current] = Py_NewRef(rv);

                    PyObject *tup = PyTuple_New(2);
                    if (tup == NULL) {
                        Py_DECREF(rv);
                        *handled = 1;
                        return NULL;
                    }
                    PyTuple_SET_ITEM(tup, 0, rv);
                    PyTuple_SET_ITEM(tup, 1, Py_NewRef(self));
                    *handled = 1;
                    return tup;
                }
                /* If inline values mutated during iternext, finish via GenericSetAttr */
                PyObject *idx0_o = PyObject_GenericGetAttr(self, jj_str_index0);
                PyObject *new_idx0 = (idx0_o != NULL && _PyLong_CheckExactAndCompact(idx0_o))
                    ? PyLong_FromSsize_t(_PyLong_CompactValue((PyLongObject *)idx0_o) + 1)
                    : NULL;
                Py_XDECREF(idx0_o);
                if (new_idx0 == NULL) {
                    Py_DECREF(rv);
                    *handled = 1;
                    return NULL;
                }
                PyObject_GenericSetAttr(self, jj_str_index0, new_idx0);
                Py_DECREF(new_idx0);
                PyObject *cur = PyObject_GenericGetAttr(self, jj_str__current);
                if (cur != NULL) {
                    PyObject_GenericSetAttr(self, jj_str__before, cur);
                    Py_DECREF(cur);
                }
                PyObject_GenericSetAttr(self, jj_str__current, rv);
                PyObject *tup = PyTuple_New(2);
                if (tup == NULL) {
                    Py_DECREF(rv);
                    *handled = 1;
                    return NULL;
                }
                PyTuple_SET_ITEM(tup, 0, rv);
                PyTuple_SET_ITEM(tup, 1, Py_NewRef(self));
                *handled = 1;
                return tup;
            }
        }
    }

    PyObject *after = PyObject_GenericGetAttr(self, jj_str__after);
    if (after == NULL) {
        PyErr_Clear();
        return NULL;
    }
    PyObject *rv = NULL;
    if (after != missing) {
        rv = after; /* steal reference */
        if (PyObject_GenericSetAttr(self, jj_str__after, missing) < 0) {
            Py_DECREF(rv);
            *handled = 1;
            return NULL;
        }
    }
    else {
        Py_DECREF(after);
        PyObject *iterator = PyObject_GenericGetAttr(self, jj_str__iterator);
        if (iterator == NULL) {
            *handled = 1;
            return NULL;
        }
        iternextfunc iternext = Py_TYPE(iterator)->tp_iternext;
        if (iternext == NULL) {
            Py_DECREF(iterator);
            return NULL;
        }
        rv = (*iternext)(iterator);
        Py_DECREF(iterator);
        if (rv == NULL) {
            if (PyErr_Occurred() && PyErr_ExceptionMatches(PyExc_StopIteration)) {
                PyErr_Clear();
            }
            *handled = 1;
            return NULL;
        }
    }

    PyObject *idx0_o = PyObject_GenericGetAttr(self, jj_str_index0);
    if (idx0_o == NULL) {
        Py_DECREF(rv);
        *handled = 1;
        return NULL;
    }
    PyObject *new_idx0 = NULL;
    if (_PyLong_CheckExactAndCompact(idx0_o)) {
        new_idx0 = PyLong_FromSsize_t(_PyLong_CompactValue((PyLongObject *)idx0_o) + 1);
    }
    else {
        PyObject *one = _PyLong_GetOne();
        new_idx0 = PyNumber_Add(idx0_o, one);
    }
    Py_DECREF(idx0_o);
    if (new_idx0 == NULL) {
        Py_DECREF(rv);
        *handled = 1;
        return NULL;
    }
    if (PyObject_GenericSetAttr(self, jj_str_index0, new_idx0) < 0) {
        Py_DECREF(new_idx0);
        Py_DECREF(rv);
        *handled = 1;
        return NULL;
    }
    Py_DECREF(new_idx0);

    PyObject *cur = PyObject_GenericGetAttr(self, jj_str__current);
    if (cur == NULL) {
        Py_DECREF(rv);
        *handled = 1;
        return NULL;
    }
    int err = PyObject_GenericSetAttr(self, jj_str__before, cur);
    Py_DECREF(cur);
    if (err < 0 || PyObject_GenericSetAttr(self, jj_str__current, rv) < 0) {
        Py_DECREF(rv);
        *handled = 1;
        return NULL;
    }

    PyObject *tup = PyTuple_New(2);
    if (tup == NULL) {
        Py_DECREF(rv);
        *handled = 1;
        return NULL;
    }
    PyTuple_SET_ITEM(tup, 0, rv); /* steals rv */
    PyTuple_SET_ITEM(tup, 1, Py_NewRef(self));
    *handled = 1;
    return tup;
}

PyObject *
_PyEval_TryFastJinjaCall(PyObject *callable, PyObject *const *args,
                         Py_ssize_t total_args, int *handled)
{
    *handled = 0;
    if (!_Py_jinja_opt_enabled || !PyFunction_Check(callable)) {
        return NULL;
    }
    PyFunctionObject *func = (PyFunctionObject *)callable;
    PyObject *aux_obj = NULL;
    int kind = jinja_classify_func(func, &aux_obj);
    if (kind == JINJA_FN_NONE) {
        return NULL;
    }

    switch (kind) {
        case JINJA_FN_MARKUPSAFE_ESCAPE_INNER: {
            if (total_args != 1 || !PyUnicode_CheckExact(args[0])) {
                return NULL;
            }
            PyObject *res = jinja_escape_unicode(args[0], NULL);
            if (res != NULL || PyErr_Occurred()) {
                *handled = 1;
                return res;
            }
            return NULL;
        }

        case JINJA_FN_MARKUPSAFE_SOFT_STR: {
            if (total_args != 1) {
                return NULL;
            }
            PyObject *s = args[0];
            *handled = 1;
            if (PyUnicode_Check(s)) {
                return Py_NewRef(s);
            }
            return PyObject_Str(s);
        }

        case JINJA_FN_MARKUPSAFE_ESCAPE: {
            if (total_args != 1 || !jinja_verify_markup_type(aux_obj)) {
                return NULL;
            }
            PyTypeObject *markup_tp = (PyTypeObject *)aux_obj;
            PyObject *s = args[0];

            /* Fast Case 1: Already an exact Markup instance */
            if (Py_IS_TYPE(s, markup_tp)) {
                *handled = 1;
                return Py_NewRef(s);
            }

            /* Fast Case 2: Exact str */
            if (PyUnicode_CheckExact(s)) {
                *handled = 1;
                return jinja_escape_unicode(s, markup_tp);
            }

            /* Fast Case 3: Exact int or float (never has __html__ or HTML special chars) */
            if (PyLong_CheckExact(s) || PyFloat_CheckExact(s)) {
                PyObject *str_s = PyObject_Str(s);
                if (str_s == NULL) {
                    *handled = 1;
                    return NULL;
                }
                assert(PyUnicode_CheckExact(str_s));
                Py_ssize_t len = PyUnicode_GET_LENGTH(str_s);
                int skind = PyUnicode_KIND(str_s);
                int is_ascii = PyUnicode_IS_ASCII(str_s);
                void *dst = NULL;
                PyObject *res = jinja_alloc_markup_buffer(markup_tp, len, skind, is_ascii, &dst);
                if (res != NULL) {
                    memcpy(dst, PyUnicode_DATA(str_s), (size_t)(len + 1) * (size_t)skind);
                    _PyASCIIObject_CAST(res)->hash = _PyASCIIObject_CAST(str_s)->hash;
                }
                Py_DECREF(str_s);
                *handled = 1;
                return res;
            }

            /* General object: check __html__ first, then str(s) + escape */
            PyObject *html_meth = NULL;
            int has_html = PyObject_GetOptionalAttr(s, jj_str___html__, &html_meth);
            if (has_html < 0) {
                *handled = 1;
                return NULL;
            }
            if (html_meth != NULL) {
                PyObject *html_res = _PyObject_CallNoArgs(html_meth);
                Py_DECREF(html_meth);
                if (html_res == NULL) {
                    *handled = 1;
                    return NULL;
                }
                if (Py_IS_TYPE(html_res, markup_tp)) {
                    *handled = 1;
                    return html_res;
                }
                if (PyUnicode_CheckExact(html_res)) {
                    Py_ssize_t len = PyUnicode_GET_LENGTH(html_res);
                    int skind = PyUnicode_KIND(html_res);
                    int is_ascii = PyUnicode_IS_ASCII(html_res);
                    void *dst = NULL;
                    PyObject *res = jinja_alloc_markup_buffer(markup_tp, len, skind, is_ascii, &dst);
                    if (res != NULL) {
                        memcpy(dst, PyUnicode_DATA(html_res), (size_t)(len + 1) * (size_t)skind);
                        _PyASCIIObject_CAST(res)->hash = _PyASCIIObject_CAST(html_res)->hash;
                    }
                    Py_DECREF(html_res);
                    *handled = 1;
                    return res;
                }
                PyObject *res = PyObject_CallOneArg(aux_obj, html_res);
                Py_DECREF(html_res);
                *handled = 1;
                return res;
            }

            PyObject *str_s = PyObject_Str(s);
            if (str_s == NULL) {
                *handled = 1;
                return NULL;
            }
            if (!PyUnicode_CheckExact(str_s)) {
                Py_DECREF(str_s);
                return NULL;
            }
            PyObject *res = jinja_escape_unicode(str_s, markup_tp);
            Py_DECREF(str_s);
            *handled = 1;
            return res;
        }

        case JINJA_FN_ENV_GETATTR: {
            if (total_args != 3 || !PyUnicode_CheckExact(args[2])) {
                return NULL;
            }
            PyObject *obj = args[1];
            PyObject *attr = args[2];

            /* Fast Case 1: dict (avoids raising & catching AttributeError on every lookup!) */
            if (PyDict_CheckExact(obj)) {
                if (_PyType_Lookup(&PyDict_Type, attr) == NULL) {
                    PyObject *val = PyDict_GetItemWithError(obj, attr);
                    if (val != NULL) {
                        *handled = 1;
                        return Py_NewRef(val);
                    }
                    if (PyErr_Occurred()) {
                        *handled = 1;
                        return NULL;
                    }
                    /* Key missing: fall back to Python so self.undefined(obj=obj, name=attr) runs */
                    return NULL;
                }
            }

            /* Fast Case 2: LoopContext.index, LoopContext.index0, LoopContext.first */
            PyObject *missing = NULL;
            PyTypeObject *obj_tp = Py_TYPE(obj);
            if (jinja_verify_loop_context_type(obj_tp, &missing)) {
                int which = 0;
                if (attr == jj_str_index || PyUnicode_CompareWithASCIIString(attr, "index") == 0) {
                    which = 1;
                }
                else if (attr == jj_str_index0 || PyUnicode_CompareWithASCIIString(attr, "index0") == 0) {
                    which = 2;
                }
                else if (attr == jj_str_first || PyUnicode_CompareWithASCIIString(attr, "first") == 0) {
                    which = 3;
                }
                if (which != 0) {
                    if ((obj_tp->tp_flags & Py_TPFLAGS_INLINE_VALUES) &&
                        _PyObject_GetManagedDict(obj) == NULL &&
                        _PyObject_InlineValues(obj)->valid &&
                        jj_loop_idx_index0 >= 0)
                    {
                        PyObject *iv = _PyObject_InlineValues(obj)->values[jj_loop_idx_index0];
                        if (iv != NULL && _PyLong_CheckExactAndCompact(iv)) {
                            Py_ssize_t idx0 = _PyLong_CompactValue((PyLongObject *)iv);
                            *handled = 1;
                            if (which == 2) {
                                return Py_NewRef(iv);
                            }
                            if (which == 1) {
                                return PyLong_FromSsize_t(idx0 + 1);
                            }
                            return PyBool_FromLong(idx0 == 0);
                        }
                    }
                    PyObject *idx0_o = PyObject_GenericGetAttr(obj, jj_str_index0);
                    if (idx0_o != NULL && _PyLong_CheckExactAndCompact(idx0_o)) {
                        Py_ssize_t idx0 = _PyLong_CompactValue((PyLongObject *)idx0_o);
                        if (which == 2) {
                            *handled = 1;
                            return idx0_o;
                        }
                        Py_DECREF(idx0_o);
                        *handled = 1;
                        if (which == 1) {
                            return PyLong_FromSsize_t(idx0 + 1);
                        }
                        return PyBool_FromLong(idx0 == 0);
                    }
                    Py_XDECREF(idx0_o);
                    PyErr_Clear();
                }
            }

            /* Fast Case 3: Inline-values object (@dataclass / standard model instance) */
            if (obj_tp->tp_getattro == PyObject_GenericGetAttr &&
                (obj_tp->tp_flags & Py_TPFLAGS_INLINE_VALUES) &&
                _PyObject_GetManagedDict(obj) == NULL &&
                _PyObject_InlineValues(obj)->valid)
            {
                PyDictKeysObject *keys = ((PyHeapTypeObject *)obj_tp)->ht_cached_keys;
                if (keys != NULL) {
                    Py_ssize_t f_idx = _PyDictKeys_StringLookupSplit(keys, attr);
                    if (f_idx >= 0) {
                        PyObject *val = _PyObject_InlineValues(obj)->values[f_idx];
                        if (val != NULL) {
                            PyObject *descr = _PyType_Lookup(obj_tp, attr);
                            if (descr == NULL || Py_TYPE(descr)->tp_descr_get == NULL) {
                                *handled = 1;
                                return Py_NewRef(val);
                            }
                        }
                    }
                }
            }

            /* Fast Case 4: General object / fallback to GetItem */
            PyObject *res = PyObject_GetAttr(obj, attr);
            if (res != NULL) {
                *handled = 1;
                return res;
            }
            if (!PyErr_ExceptionMatches(PyExc_AttributeError)) {
                *handled = 1;
                return NULL;
            }
            PyErr_Clear();
            res = PyObject_GetItem(obj, attr);
            if (res != NULL) {
                *handled = 1;
                return res;
            }
            if (PyErr_ExceptionMatches(PyExc_TypeError) ||
                PyErr_ExceptionMatches(PyExc_LookupError) ||
                PyErr_ExceptionMatches(PyExc_AttributeError))
            {
                PyErr_Clear();
                return NULL; /* Fall back to Python for self.undefined(...) */
            }
            *handled = 1;
            return NULL;
        }

        case JINJA_FN_ENV_GETITEM: {
            if (total_args != 3) {
                return NULL;
            }
            PyObject *obj = args[1];
            PyObject *arg = args[2];

            if (PyDict_CheckExact(obj)) {
                PyObject *val = PyDict_GetItemWithError(obj, arg);
                if (val != NULL) {
                    *handled = 1;
                    return Py_NewRef(val);
                }
                if (PyErr_Occurred()) {
                    if (PyErr_ExceptionMatches(PyExc_TypeError)) {
                        PyErr_Clear();
                        return NULL;
                    }
                    *handled = 1;
                    return NULL;
                }
                return NULL;
            }
            if ((PyList_CheckExact(obj) || PyTuple_CheckExact(obj)) &&
                _PyLong_CheckExactAndCompact(arg))
            {
                Py_ssize_t idx = _PyLong_CompactValue((PyLongObject *)arg);
                Py_ssize_t n = PyList_CheckExact(obj) ? PyList_GET_SIZE(obj) : PyTuple_GET_SIZE(obj);
                if (idx < 0) {
                    idx += n;
                }
                if (idx >= 0 && idx < n) {
                    PyObject *item = PyList_CheckExact(obj)
                        ? PyList_GET_ITEM(obj, idx)
                        : PyTuple_GET_ITEM(obj, idx);
                    *handled = 1;
                    return Py_NewRef(item);
                }
                return NULL;
            }

            PyObject *res = PyObject_GetItem(obj, arg);
            if (res != NULL) {
                *handled = 1;
                return res;
            }
            if (PyErr_ExceptionMatches(PyExc_AttributeError) ||
                PyErr_ExceptionMatches(PyExc_TypeError) ||
                PyErr_ExceptionMatches(PyExc_LookupError))
            {
                PyErr_Clear();
                if (PyUnicode_CheckExact(arg)) {
                    res = PyObject_GetAttr(obj, arg);
                    if (res != NULL) {
                        *handled = 1;
                        return res;
                    }
                    if (PyErr_ExceptionMatches(PyExc_AttributeError)) {
                        PyErr_Clear();
                        return NULL;
                    }
                    *handled = 1;
                    return NULL;
                }
                return NULL;
            }
            *handled = 1;
            return NULL;
        }

        case JINJA_FN_CTX_RESOLVE_OR_MISSING: {
            if (total_args != 2 || aux_obj == NULL) {
                return NULL;
            }
            PyObject *ctx = args[0];
            PyObject *key = args[1];
            PyTypeObject *ctx_tp = Py_TYPE(ctx);
            PyObject *vars = NULL;
            PyObject *parent = NULL;
            int borrowed_vp = 0;

            if ((ctx_tp->tp_flags & Py_TPFLAGS_INLINE_VALUES) &&
                _PyObject_GetManagedDict(ctx) == NULL &&
                _PyObject_InlineValues(ctx)->valid)
            {
                if (ctx_tp != jj_cached_ctx_tp ||
                    ctx_tp->tp_version_tag == 0 ||
                    ctx_tp->tp_version_tag != jj_cached_ctx_ver)
                {
                    PyDictKeysObject *keys = ((PyHeapTypeObject *)ctx_tp)->ht_cached_keys;
                    if (keys != NULL &&
                        _PyType_Lookup(ctx_tp, jj_str_vars) == NULL &&
                        _PyType_Lookup(ctx_tp, jj_str_parent) == NULL)
                    {
                        jj_ctx_idx_vars = _PyDictKeys_StringLookupSplit(keys, jj_str_vars);
                        jj_ctx_idx_parent = _PyDictKeys_StringLookupSplit(keys, jj_str_parent);
                        jj_cached_ctx_tp = ctx_tp;
                        jj_cached_ctx_ver = ctx_tp->tp_version_tag;
                    }
                }
                if (ctx_tp == jj_cached_ctx_tp &&
                    jj_ctx_idx_vars >= 0 && jj_ctx_idx_parent >= 0)
                {
                    PyDictValues *vals = _PyObject_InlineValues(ctx);
                    vars = vals->values[jj_ctx_idx_vars];
                    parent = vals->values[jj_ctx_idx_parent];
                    if (vars != NULL && parent != NULL &&
                        PyDict_CheckExact(vars) && PyDict_CheckExact(parent))
                    {
                        borrowed_vp = 1;
                    }
                }
            }

            if (!borrowed_vp) {
                vars = PyObject_GenericGetAttr(ctx, jj_str_vars);
                if (vars == NULL || !PyDict_CheckExact(vars)) {
                    Py_XDECREF(vars);
                    PyErr_Clear();
                    return NULL;
                }
                parent = PyObject_GenericGetAttr(ctx, jj_str_parent);
                if (parent == NULL || !PyDict_CheckExact(parent)) {
                    Py_DECREF(vars);
                    Py_XDECREF(parent);
                    PyErr_Clear();
                    return NULL;
                }
            }

            if (PyDict_GET_SIZE(vars) > 0) {
                PyObject *val = PyDict_GetItemWithError(vars, key);
                if (val != NULL) {
                    if (!borrowed_vp) {
                        Py_DECREF(vars);
                        Py_DECREF(parent);
                    }
                    *handled = 1;
                    return Py_NewRef(val);
                }
                if (PyErr_Occurred()) {
                    if (!borrowed_vp) {
                        Py_DECREF(vars);
                        Py_DECREF(parent);
                    }
                    *handled = 1;
                    return NULL;
                }
            }

            PyObject *val = PyDict_GetItemWithError(parent, key);
            if (!borrowed_vp) {
                Py_DECREF(vars);
                Py_DECREF(parent);
            }
            if (val != NULL) {
                *handled = 1;
                return Py_NewRef(val);
            }
            if (PyErr_Occurred()) {
                *handled = 1;
                return NULL;
            }
            *handled = 1;
            return Py_NewRef(aux_obj);
        }

        case JINJA_FN_FILTER_UPPER:
        case JINJA_FN_FILTER_LOWER: {
            if (total_args != 1) {
                return NULL;
            }
            PyObject *s = args[0];
            PyObject *str_s = PyUnicode_Check(s) ? Py_NewRef(s) : PyObject_Str(s);
            if (str_s == NULL) {
                *handled = 1;
                return NULL;
            }
            PyObject *res = PyObject_CallMethodNoArgs(
                str_s, (kind == JINJA_FN_FILTER_UPPER) ? jj_str_upper : jj_str_lower);
            Py_DECREF(str_s);
            *handled = 1;
            return res;
        }

        case JINJA_FN_FILTER_DEFAULT: {
            if (total_args < 1 || total_args > 3 || aux_obj == NULL) {
                return NULL;
            }
            PyObject *undef_tp = aux_obj;
            PyObject *value = args[0];
            int is_undef = 0;
            if (PyUnicode_CheckExact(value) || PyLong_CheckExact(value) ||
                PyFloat_CheckExact(value) || PyDict_CheckExact(value) ||
                PyList_CheckExact(value) || PyTuple_CheckExact(value) ||
                PyBool_Check(value) || value == Py_None)
            {
                is_undef = 0;
            }
            else if (Py_IS_TYPE(value, (PyTypeObject *)undef_tp)) {
                is_undef = 1;
            }
            else {
                is_undef = PyObject_IsInstance(value, undef_tp);
                if (is_undef < 0) {
                    *handled = 1;
                    return NULL;
                }
            }
            if (is_undef) {
                PyObject *def_val = (total_args >= 2)
                    ? args[1]
                    : Py_GetConstant(Py_CONSTANT_EMPTY_STR);
                *handled = 1;
                return Py_NewRef(def_val);
            }
            if (total_args == 3 && args[2] != Py_False) {
                int b = (args[2] == Py_True) ? 1 : PyObject_IsTrue(args[2]);
                if (b < 0) {
                    *handled = 1;
                    return NULL;
                }
                if (b) {
                    int v_true = PyObject_IsTrue(value);
                    if (v_true < 0) {
                        *handled = 1;
                        return NULL;
                    }
                    if (!v_true) {
                        *handled = 1;
                        return Py_NewRef(args[1]);
                    }
                }
            }
            *handled = 1;
            return Py_NewRef(value);
        }

        default:
            return NULL;
    }
}



