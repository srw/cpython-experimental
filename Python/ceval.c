/* Execute compiled code */

#include "ceval.h"
#include "pycore_long.h"

#ifdef HAVE_PTHREAD_NP_H
#  include <pthread_np.h>         // pthread_attr_get_np()
#endif


int
Py_GetRecursionLimit(void)
{
    PyInterpreterState *interp = _PyInterpreterState_GET();
    return interp->ceval.recursion_limit;
}

void
Py_SetRecursionLimit(int new_limit)
{
    PyInterpreterState *interp = _PyInterpreterState_GET();
    _PyEval_StopTheWorld(interp);
    interp->ceval.recursion_limit = new_limit;
    _Py_FOR_EACH_TSTATE_BEGIN(interp, p) {
        int depth = p->py_recursion_limit - p->py_recursion_remaining;
        p->py_recursion_limit = new_limit;
        p->py_recursion_remaining = new_limit - depth;
    }
    _Py_FOR_EACH_TSTATE_END(interp);
    _PyEval_StartTheWorld(interp);
}

int
_Py_ReachedRecursionLimitWithMargin(PyThreadState *tstate, int margin_count)
{
    uintptr_t here_addr = _Py_get_machine_stack_pointer();
    _PyThreadStateImpl *_tstate = (_PyThreadStateImpl *)tstate;
#if _Py_STACK_GROWS_DOWN
    if (here_addr > _tstate->c_stack_soft_limit + margin_count * _PyOS_STACK_MARGIN_BYTES) {
#else
    if (here_addr <= _tstate->c_stack_soft_limit - margin_count * _PyOS_STACK_MARGIN_BYTES) {
#endif
        return 0;
    }
    if (_tstate->c_stack_hard_limit == 0) {
        _Py_InitializeRecursionLimits(tstate);
    }
#if _Py_STACK_GROWS_DOWN
    return here_addr <= _tstate->c_stack_soft_limit + margin_count * _PyOS_STACK_MARGIN_BYTES &&
        here_addr >= _tstate->c_stack_soft_limit - 2 * _PyOS_STACK_MARGIN_BYTES;
#else
    return here_addr > _tstate->c_stack_soft_limit - margin_count * _PyOS_STACK_MARGIN_BYTES &&
        here_addr <= _tstate->c_stack_soft_limit + 2 * _PyOS_STACK_MARGIN_BYTES;
#endif
}

#if defined(_Py_LINKER_THREAD_STACK_SIZE)
#  define Py_C_STACK_SIZE _Py_LINKER_THREAD_STACK_SIZE
#elif defined(__s390x__)
#  define Py_C_STACK_SIZE 320000
#elif defined(_WIN32)
   // Don't define Py_C_STACK_SIZE, ask the O/S
#elif defined(__ANDROID__)
#  define Py_C_STACK_SIZE 1200000
#elif defined(__sparc__)
#  define Py_C_STACK_SIZE 1600000
#elif defined(__hppa__) || defined(__powerpc64__)
#  define Py_C_STACK_SIZE 2000000
#else
#  define Py_C_STACK_SIZE 4000000
#endif

#if defined(__EMSCRIPTEN__)

// Temporary workaround to make `pthread_getattr_np` work on Emscripten.
// Emscripten 4.0.6 will contain a fix:
// https://github.com/emscripten-core/emscripten/pull/23887

#include "emscripten/stack.h"

#define pthread_attr_t workaround_pthread_attr_t
#define pthread_attr_init workaround_pthread_attr_init
#define pthread_getattr_np workaround_pthread_getattr_np
#define pthread_attr_getguardsize workaround_pthread_attr_getguardsize
#define pthread_attr_getstack workaround_pthread_attr_getstack
#define pthread_attr_destroy workaround_pthread_attr_destroy

typedef struct {
    void *_a_stackaddr;
    size_t _a_stacksize, _a_guardsize;
} pthread_attr_t;

extern __attribute__((__visibility__("hidden"))) unsigned __default_guardsize;

int pthread_attr_init(pthread_attr_t *a)
{
	return 0;
}

// Modified version of pthread_getattr_np from the upstream PR.

int pthread_getattr_np(pthread_t thread, pthread_attr_t *attr) {
  attr->_a_stackaddr = (void*)emscripten_stack_get_base();
  attr->_a_stacksize = emscripten_stack_get_base() - emscripten_stack_get_end();
  attr->_a_guardsize = __default_guardsize;
  return 0;
}

// These three functions copied without any changes from Emscripten libc.

int pthread_attr_getguardsize(const pthread_attr_t *restrict a, size_t *restrict size)
{
	*size = a->_a_guardsize;
	return 0;
}

int pthread_attr_getstack(const pthread_attr_t *restrict a, void **restrict addr, size_t *restrict size)
{
/// XXX musl is not standard-conforming? It should not report EINVAL if _a_stackaddr is zero, and it should
///     report EINVAL if a is null: http://pubs.opengroup.org/onlinepubs/009695399/functions/pthread_attr_getstack.html
	if (!a) return EINVAL;
//	if (!a->_a_stackaddr)
//		return EINVAL;

	*size = a->_a_stacksize;
	*addr = (void *)(a->_a_stackaddr - *size);
	return 0;
}

int pthread_attr_destroy(pthread_attr_t *a)
{
	return 0;
}

#endif

static void
hardware_stack_limits(uintptr_t *base, uintptr_t *top, uintptr_t sp)
{
#ifdef WIN32
    ULONG_PTR low, high;
    GetCurrentThreadStackLimits(&low, &high);
    *top = (uintptr_t)high;
    ULONG guarantee = 0;
#ifdef MS_WINDOWS_DESKTOP
    SetThreadStackGuarantee(&guarantee);
#endif
    *base = (uintptr_t)low + guarantee;
#elif defined(__APPLE__)
    pthread_t this_thread = pthread_self();
    void *stack_addr = pthread_get_stackaddr_np(this_thread); // top of the stack
    size_t stack_size = pthread_get_stacksize_np(this_thread);
    *top = (uintptr_t)stack_addr;
    *base = ((uintptr_t)stack_addr) - stack_size;
#else
    // musl supports HAVE_PTHREAD_GETATTR_NP, but the resulting stack size
    // (on alpine at least) is much smaller than expected and imposes undue
    // limits compared to the old stack size estimation. musl doesn't give
    // us a way to detect it, so we have to assume any non-glibc,
    // non-Android Linux is musl and mustn't rely on pthread_getattr_np.
#  if (defined(HAVE_PTHREAD_GETATTR_NP) || defined(_Py_HAVE_PTHREAD_ATTR_GET_NP)) \
        && !defined(_AIX) && !defined(__NetBSD__) \
        && (defined(__GLIBC__) || defined(__ANDROID__) || !defined(__linux__))
    size_t stack_size, guard_size;
    void *stack_addr;
    pthread_attr_t attr;

    int err = pthread_attr_init(&attr);
#ifdef _Py_HAVE_PTHREAD_ATTR_GET_NP
    err |= pthread_attr_get_np(pthread_self(), &attr);
#else
    err |= pthread_getattr_np(pthread_self(), &attr);
#endif
    if (err == 0) {
        err = pthread_attr_getguardsize(&attr, &guard_size);
        err |= pthread_attr_getstack(&attr, &stack_addr, &stack_size);
        err |= pthread_attr_destroy(&attr);
    }
    if (err == 0) {
        *base = ((uintptr_t)stack_addr) + guard_size;
        *top = (uintptr_t)stack_addr + stack_size;
        return;
    }
#  endif

    // Add some space for caller function then round to minimum page size
    // This is a guess at the top of the stack, but should be a reasonably
    // good guess if called from _PyThreadState_Attach when creating a thread.
    // If the thread is attached deep in a call stack, then the guess will be poor.
#if _Py_STACK_GROWS_DOWN
    uintptr_t top_addr = _Py_SIZE_ROUND_UP(sp + 8*sizeof(void*), SYSTEM_PAGE_SIZE);
    *top = top_addr;
    *base = top_addr - Py_C_STACK_SIZE;
#  else
    uintptr_t base_addr = _Py_SIZE_ROUND_DOWN(sp - 8*sizeof(void*), SYSTEM_PAGE_SIZE);
    *base = base_addr;
    *top = base_addr + Py_C_STACK_SIZE;
#endif
#endif
}

static void
tstate_set_stack(PyThreadState *tstate,
                 uintptr_t base, uintptr_t top)
{
    assert(base < top);
    assert((top - base) >= _PyOS_MIN_STACK_SIZE);

#ifdef _Py_THREAD_SANITIZER
    // Thread sanitizer crashes if we use more than half the stack.
    uintptr_t stacksize = top - base;
#  if _Py_STACK_GROWS_DOWN
    base += stacksize/2;
#  else
    top -= stacksize/2;
#  endif
#endif
    _PyThreadStateImpl *_tstate = (_PyThreadStateImpl *)tstate;
#if _Py_STACK_GROWS_DOWN
    _tstate->c_stack_top = top;
    _tstate->c_stack_hard_limit = base + _PyOS_STACK_MARGIN_BYTES;
    _tstate->c_stack_soft_limit = base + _PyOS_STACK_MARGIN_BYTES * 2;
#  ifndef NDEBUG
    // Sanity checks
    _PyThreadStateImpl *ts = (_PyThreadStateImpl *)tstate;
    assert(ts->c_stack_hard_limit <= ts->c_stack_soft_limit);
    assert(ts->c_stack_soft_limit < ts->c_stack_top);
#  endif
#else
    _tstate->c_stack_top = base;
    _tstate->c_stack_hard_limit = top - _PyOS_STACK_MARGIN_BYTES;
    _tstate->c_stack_soft_limit = top - _PyOS_STACK_MARGIN_BYTES * 2;
#  ifndef NDEBUG
    // Sanity checks
    _PyThreadStateImpl *ts = (_PyThreadStateImpl *)tstate;
    assert(ts->c_stack_hard_limit >= ts->c_stack_soft_limit);
    assert(ts->c_stack_soft_limit > ts->c_stack_top);
#  endif
#endif
}


void
_Py_InitializeRecursionLimits(PyThreadState *tstate)
{
    uintptr_t base, top;
    uintptr_t here_addr = _Py_get_machine_stack_pointer();
    hardware_stack_limits(&base, &top, here_addr);
    assert(top != 0);

    tstate_set_stack(tstate, base, top);
    _PyThreadStateImpl *ts = (_PyThreadStateImpl *)tstate;
    ts->c_stack_init_base = base;
    ts->c_stack_init_top = top;
}


int
PyUnstable_ThreadState_SetStackProtection(PyThreadState *tstate,
                                void *stack_start_addr, size_t stack_size)
{
    if (stack_size < _PyOS_MIN_STACK_SIZE) {
        PyErr_Format(PyExc_ValueError,
                     "stack_size must be at least %zu bytes",
                     _PyOS_MIN_STACK_SIZE);
        return -1;
    }

    uintptr_t base = (uintptr_t)stack_start_addr;
    uintptr_t top = base + stack_size;
    tstate_set_stack(tstate, base, top);
    return 0;
}


void
PyUnstable_ThreadState_ResetStackProtection(PyThreadState *tstate)
{
    _PyThreadStateImpl *ts = (_PyThreadStateImpl *)tstate;
    if (ts->c_stack_init_top != 0) {
        tstate_set_stack(tstate,
                         ts->c_stack_init_base,
                         ts->c_stack_init_top);
        return;
    }

    _Py_InitializeRecursionLimits(tstate);
}


/* The function _Py_EnterRecursiveCallTstate() only calls _Py_CheckRecursiveCall()
   if the stack pointer is beyond c_stack_soft_limit. */
int
_Py_CheckRecursiveCall(PyThreadState *tstate, const char *where)
{
    _PyThreadStateImpl *_tstate = (_PyThreadStateImpl *)tstate;
    uintptr_t here_addr = _Py_get_machine_stack_pointer();
    assert(_tstate->c_stack_soft_limit != 0);
    assert(_tstate->c_stack_hard_limit != 0);
#if _Py_STACK_GROWS_DOWN
    if (here_addr < _tstate->c_stack_hard_limit) {
        if (here_addr < _tstate->c_stack_hard_limit - _PyOS_STACK_MARGIN_BYTES) {
            // Far out of bounds -- Assume stack switching has occurred
            return 0;
        }
        int kbytes_used = (int)(_tstate->c_stack_top - here_addr)/1024;
#else
    if (here_addr > _tstate->c_stack_hard_limit) {
        if (here_addr > _tstate->c_stack_hard_limit + _PyOS_STACK_MARGIN_BYTES) {
            // Far out of bounds -- Assume stack switching has occurred
            return 0;
        }
        int kbytes_used = (int)(here_addr - _tstate->c_stack_top)/1024;
#endif
        /* Too much stack used to safely raise an exception. Give up. */
        char buffer[80];
        snprintf(buffer, 80, "Unrecoverable stack overflow (used %d kB)%s", kbytes_used, where);
        Py_FatalError(buffer);
    }
    if (tstate->recursion_headroom) {
        return 0;
    }
    else {
#if _Py_STACK_GROWS_DOWN
        int kbytes_used = (int)(_tstate->c_stack_top - here_addr)/1024;
#else
        int kbytes_used = (int)(here_addr - _tstate->c_stack_top)/1024;
#endif
        tstate->recursion_headroom++;
        _PyErr_Format(tstate, PyExc_RecursionError,
                    "Stack overflow (used %d kB)%s",
                    kbytes_used,
                    where);
        tstate->recursion_headroom--;
        return -1;
    }
}


const binaryfunc _PyEval_BinaryOps[] = {
    [NB_ADD] = PyNumber_Add,
    [NB_AND] = PyNumber_And,
    [NB_FLOOR_DIVIDE] = PyNumber_FloorDivide,
    [NB_LSHIFT] = PyNumber_Lshift,
    [NB_MATRIX_MULTIPLY] = PyNumber_MatrixMultiply,
    [NB_MULTIPLY] = PyNumber_Multiply,
    [NB_REMAINDER] = PyNumber_Remainder,
    [NB_OR] = PyNumber_Or,
    [NB_POWER] = _PyNumber_PowerNoMod,
    [NB_RSHIFT] = PyNumber_Rshift,
    [NB_SUBTRACT] = PyNumber_Subtract,
    [NB_TRUE_DIVIDE] = PyNumber_TrueDivide,
    [NB_XOR] = PyNumber_Xor,
    [NB_INPLACE_ADD] = PyNumber_InPlaceAdd,
    [NB_INPLACE_AND] = PyNumber_InPlaceAnd,
    [NB_INPLACE_FLOOR_DIVIDE] = PyNumber_InPlaceFloorDivide,
    [NB_INPLACE_LSHIFT] = PyNumber_InPlaceLshift,
    [NB_INPLACE_MATRIX_MULTIPLY] = PyNumber_InPlaceMatrixMultiply,
    [NB_INPLACE_MULTIPLY] = PyNumber_InPlaceMultiply,
    [NB_INPLACE_REMAINDER] = PyNumber_InPlaceRemainder,
    [NB_INPLACE_OR] = PyNumber_InPlaceOr,
    [NB_INPLACE_POWER] = _PyNumber_InPlacePowerNoMod,
    [NB_INPLACE_RSHIFT] = PyNumber_InPlaceRshift,
    [NB_INPLACE_SUBTRACT] = PyNumber_InPlaceSubtract,
    [NB_INPLACE_TRUE_DIVIDE] = PyNumber_InPlaceTrueDivide,
    [NB_INPLACE_XOR] = PyNumber_InPlaceXor,
    [NB_SUBSCR] = PyObject_GetItem,
};

const conversion_func _PyEval_ConversionFuncs[4] = {
    [FVC_STR] = PyObject_Str,
    [FVC_REPR] = PyObject_Repr,
    [FVC_ASCII] = PyObject_ASCII
};

const _Py_SpecialMethod _Py_SpecialMethods[] = {
    [SPECIAL___ENTER__] = {
        .name = &_Py_ID(__enter__),
        .error = (
            "'%T' object does not support the context manager protocol "
            "(missed __enter__ method)"
        ),
        .error_suggestion = (
            "'%T' object does not support the context manager protocol "
            "(missed __enter__ method) but it supports the asynchronous "
            "context manager protocol. Did you mean to use 'async with'?"
        )
    },
    [SPECIAL___EXIT__] = {
        .name = &_Py_ID(__exit__),
        .error = (
            "'%T' object does not support the context manager protocol "
            "(missed __exit__ method)"
        ),
        .error_suggestion = (
            "'%T' object does not support the context manager protocol "
            "(missed __exit__ method) but it supports the asynchronous "
            "context manager protocol. Did you mean to use 'async with'?"
        )
    },
    [SPECIAL___AENTER__] = {
        .name = &_Py_ID(__aenter__),
        .error = (
            "'%T' object does not support the asynchronous "
            "context manager protocol (missed __aenter__ method)"
        ),
        .error_suggestion = (
            "'%T' object does not support the asynchronous context manager "
            "protocol (missed __aenter__ method) but it supports the context "
            "manager protocol. Did you mean to use 'with'?"
        )
    },
    [SPECIAL___AEXIT__] = {
        .name = &_Py_ID(__aexit__),
        .error = (
            "'%T' object does not support the asynchronous "
            "context manager protocol (missed __aexit__ method)"
        ),
        .error_suggestion = (
            "'%T' object does not support the asynchronous context manager "
            "protocol (missed __aexit__ method) but it supports the context "
            "manager protocol. Did you mean to use 'with'?"
        )
    }
};

const size_t _Py_FunctionAttributeOffsets[] = {
    [MAKE_FUNCTION_CLOSURE] = offsetof(PyFunctionObject, func_closure),
    [MAKE_FUNCTION_ANNOTATIONS] = offsetof(PyFunctionObject, func_annotations),
    [MAKE_FUNCTION_KWDEFAULTS] = offsetof(PyFunctionObject, func_kwdefaults),
    [MAKE_FUNCTION_DEFAULTS] = offsetof(PyFunctionObject, func_defaults),
    [MAKE_FUNCTION_ANNOTATE] = offsetof(PyFunctionObject, func_annotate),
};

// PEP 634: Structural Pattern Matching


// Return a tuple of values corresponding to keys, with error checks for
// duplicate/missing keys.
PyObject *
_PyEval_MatchKeys(PyThreadState *tstate, PyObject *map, PyObject *keys)
{
    assert(PyTuple_CheckExact(keys));
    Py_ssize_t nkeys = PyTuple_GET_SIZE(keys);
    if (!nkeys) {
        // No keys means no items.
        return PyTuple_New(0);
    }
    PyObject *seen = NULL;
    PyObject *dummy = NULL;
    PyObject *values = NULL;
    // We use the two argument form of map.get(key, default) for two reasons:
    // - Atomically check for a key and get its value without error handling.
    // - Don't cause key creation or resizing in dict subclasses like
    //   collections.defaultdict that define __missing__ (or similar).
    _PyCStackRef self, method;
    _PyThreadState_PushCStackRef(tstate, &self);
    _PyThreadState_PushCStackRef(tstate, &method);
    self.ref = PyStackRef_FromPyObjectBorrow(map);
    int res = _PyObject_GetMethodStackRef(tstate, &self.ref, &_Py_ID(get), &method.ref);
    if (res < 0) {
        goto fail;
    }
    PyObject *get = PyStackRef_AsPyObjectBorrow(method.ref);
    seen = PySet_New(NULL);
    if (seen == NULL) {
        goto fail;
    }
    // dummy = object()
    dummy = _PyObject_CallNoArgs((PyObject *)&PyBaseObject_Type);
    if (dummy == NULL) {
        goto fail;
    }
    values = PyTuple_New(nkeys);
    if (values == NULL) {
        goto fail;
    }
    for (Py_ssize_t i = 0; i < nkeys; i++) {
        PyObject *key = PyTuple_GET_ITEM(keys, i);
        if (PySet_Contains(seen, key) || PySet_Add(seen, key)) {
            if (!_PyErr_Occurred(tstate)) {
                // Seen it before!
                _PyErr_Format(tstate, PyExc_ValueError,
                              "mapping pattern checks duplicate key (%R)", key);
            }
            goto fail;
        }
        PyObject *self_obj = PyStackRef_AsPyObjectBorrow(self.ref);
        PyObject *args[] = { self_obj, key, dummy };
        PyObject *value = NULL;
        if (!PyStackRef_IsNull(self.ref)) {
            value = PyObject_Vectorcall(get, args, 3, NULL);
        }
        else {
            value = PyObject_Vectorcall(get, &args[1], 2, NULL);
        }
        if (value == NULL) {
            goto fail;
        }
        if (value == dummy) {
            // key not in map!
            Py_DECREF(value);
            Py_DECREF(values);
            // Return None:
            values = Py_NewRef(Py_None);
            goto done;
        }
        PyTuple_SET_ITEM(values, i, value);
    }
    // Success:
done:
    _PyThreadState_PopCStackRef(tstate, &method);
    _PyThreadState_PopCStackRef(tstate, &self);
    Py_DECREF(seen);
    Py_DECREF(dummy);
    return values;
fail:
    _PyThreadState_PopCStackRef(tstate, &method);
    _PyThreadState_PopCStackRef(tstate, &self);
    Py_XDECREF(seen);
    Py_XDECREF(dummy);
    Py_XDECREF(values);
    return NULL;
}

// Extract a named attribute from the subject, with additional bookkeeping to
// raise TypeErrors for repeated lookups. On failure, return NULL (with no
// error set). Use _PyErr_Occurred(tstate) to disambiguate.
static PyObject *
match_class_attr(PyThreadState *tstate, PyObject *subject, PyObject *type,
                 PyObject *name, PyObject *seen)
{
    assert(PyUnicode_CheckExact(name));
    // Only check for duplicates if seen is not NULL.
    if (seen != NULL) {
        assert(PySet_CheckExact(seen));
        if (PySet_Contains(seen, name) || PySet_Add(seen, name)) {
            if (!_PyErr_Occurred(tstate)) {
                // Seen it before!
                _PyErr_Format(tstate, PyExc_TypeError,
                            "%s() got multiple sub-patterns for attribute %R",
                            ((PyTypeObject*)type)->tp_name, name);
            }
            return NULL;
        }
    }
    PyObject *attr;
    (void)PyObject_GetOptionalAttr(subject, name, &attr);
    return attr;
}

// On success (match), return a tuple of extracted attributes. On failure (no
// match), return NULL. Use _PyErr_Occurred(tstate) to disambiguate.
PyObject*
_PyEval_MatchClass(PyThreadState *tstate, PyObject *subject, PyObject *type,
                   Py_ssize_t nargs, PyObject *kwargs)
{
    if (!PyType_Check(type)) {
        const char *e = "class pattern must refer to a class";
        _PyErr_Format(tstate, PyExc_TypeError, e);
        return NULL;
    }
    assert(PyTuple_CheckExact(kwargs));
    // First, an isinstance check:
    if (PyObject_IsInstance(subject, type) <= 0) {
        return NULL;
    }
    // Short circuit if there aren't any arguments:
    Py_ssize_t nkwargs = PyTuple_GET_SIZE(kwargs);
    Py_ssize_t nattrs = nargs + nkwargs;
    if (!nattrs) {
        return PyTuple_New(0);
    }
    // So far so good:
    PyObject *seen = NULL;
    // Only check for duplicates if there is at least one positional attribute
    // and two or more attributes in total. Duplicate keyword attributes are
    // detected during the compile stage and raise a SyntaxError.
    if (nargs > 0 && nattrs > 1) {
        seen = PySet_New(NULL);
        if (seen == NULL) {
            return NULL;
        }
    }
    PyObject *attrs = PyTuple_New(nattrs);
    if (attrs == NULL) {
        Py_XDECREF(seen);
        return NULL;
    }
    // NOTE: From this point on, goto fail on failure:
    PyObject *match_args = NULL;
    // First, the positional subpatterns:
    if (nargs) {
        int match_self = 0;
        if (PyObject_GetOptionalAttr(type, &_Py_ID(__match_args__), &match_args) < 0) {
            goto fail;
        }
        if (match_args) {
            if (!PyTuple_CheckExact(match_args)) {
                const char *e = "%s.__match_args__ must be a tuple (got %s)";
                _PyErr_Format(tstate, PyExc_TypeError, e,
                              ((PyTypeObject *)type)->tp_name,
                              Py_TYPE(match_args)->tp_name);
                goto fail;
            }
        }
        else {
            // _Py_TPFLAGS_MATCH_SELF is only acknowledged if the type does not
            // define __match_args__. This is natural behavior for subclasses:
            // it's as if __match_args__ is some "magic" value that is lost as
            // soon as they redefine it.
            match_args = PyTuple_New(0);
            match_self = PyType_HasFeature((PyTypeObject*)type,
                                            _Py_TPFLAGS_MATCH_SELF);
        }
        assert(PyTuple_CheckExact(match_args));
        Py_ssize_t allowed = match_self ? 1 : PyTuple_GET_SIZE(match_args);
        if (allowed < nargs) {
            const char *plural = (allowed == 1) ? "" : "s";
            _PyErr_Format(tstate, PyExc_TypeError,
                          "%s() accepts %zd positional sub-pattern%s (%zd given)",
                          ((PyTypeObject*)type)->tp_name,
                          allowed, plural, nargs);
            goto fail;
        }
        if (match_self) {
            // Easy. Copy the subject itself, and move on to kwargs.
            assert(PyTuple_GET_ITEM(attrs, 0) == NULL);
            PyTuple_SET_ITEM(attrs, 0, Py_NewRef(subject));
        }
        else {
            for (Py_ssize_t i = 0; i < nargs; i++) {
                PyObject *name = PyTuple_GET_ITEM(match_args, i);
                if (!PyUnicode_CheckExact(name)) {
                    _PyErr_Format(tstate, PyExc_TypeError,
                                  "__match_args__ elements must be strings "
                                  "(got %s)", Py_TYPE(name)->tp_name);
                    goto fail;
                }
                PyObject *attr = match_class_attr(tstate, subject, type, name,
                                                  seen);
                if (attr == NULL) {
                    goto fail;
                }
                assert(PyTuple_GET_ITEM(attrs, i) == NULL);
                PyTuple_SET_ITEM(attrs, i, attr);
            }
        }
        Py_CLEAR(match_args);
    }
    // Finally, the keyword subpatterns:
    for (Py_ssize_t i = 0; i < nkwargs; i++) {
        PyObject *name = PyTuple_GET_ITEM(kwargs, i);
        PyObject *attr = match_class_attr(tstate, subject, type, name, seen);
        if (attr == NULL) {
            goto fail;
        }
        assert(PyTuple_GET_ITEM(attrs, nargs + i) == NULL);
        PyTuple_SET_ITEM(attrs, nargs + i, attr);
    }
    Py_XDECREF(seen);
    return attrs;
fail:
    // We really don't care whether an error was raised or not... that's our
    // caller's problem. All we know is that the match failed.
    Py_XDECREF(match_args);
    Py_XDECREF(seen);
    Py_DECREF(attrs);
    return NULL;
}


static int do_raise(PyThreadState *tstate, PyObject *exc, PyObject *cause);

PyObject *
PyEval_EvalCode(PyObject *co, PyObject *globals, PyObject *locals)
{
    PyThreadState *tstate = _PyThreadState_GET();
    if (locals == NULL) {
        locals = globals;
    }
    PyObject *builtins = _PyDict_LoadBuiltinsFromGlobals(globals);
    if (builtins == NULL) {
        return NULL;
    }
    PyFrameConstructor desc = {
        .fc_globals = globals,
        .fc_builtins = builtins,
        .fc_name = ((PyCodeObject *)co)->co_name,
        .fc_qualname = ((PyCodeObject *)co)->co_name,
        .fc_code = co,
        .fc_defaults = NULL,
        .fc_kwdefaults = NULL,
        .fc_closure = NULL
    };
    PyFunctionObject *func = _PyFunction_FromConstructor(&desc);
    _Py_DECREF_BUILTINS(builtins);
    if (func == NULL) {
        return NULL;
    }
    EVAL_CALL_STAT_INC(EVAL_CALL_LEGACY);
    PyObject *res = _PyEval_Vector(tstate, func, locals, NULL, 0, NULL);
    Py_DECREF(func);
    return res;
}


/* Interpreter main loop */

PyObject *
PyEval_EvalFrame(PyFrameObject *f)
{
    /* Function kept for backward compatibility */
    PyThreadState *tstate = _PyThreadState_GET();
    return _PyEval_EvalFrame(tstate, f->f_frame, 0);
}

PyObject *
PyEval_EvalFrameEx(PyFrameObject *f, int throwflag)
{
    PyThreadState *tstate = _PyThreadState_GET();
    return _PyEval_EvalFrame(tstate, f->f_frame, throwflag);
}

#include "ceval_macros.h"


/* Helper functions to keep the size of the largest uops down */

PyObject *
_Py_VectorCall_StackRefSteal(
    _PyStackRef callable,
    _PyStackRef *arguments,
    int total_args,
    _PyStackRef kwnames)
{
    PyObject *res;
    STACKREFS_TO_PYOBJECTS(arguments, total_args, args_o);
    if (CONVERSION_FAILED(args_o)) {
        res = NULL;
        goto cleanup;
    }
    PyObject *callable_o = PyStackRef_AsPyObjectBorrow(callable);
    PyObject *kwnames_o = PyStackRef_AsPyObjectBorrow(kwnames);
    int positional_args = total_args;
    if (kwnames_o != NULL) {
        positional_args -= (int)PyTuple_GET_SIZE(kwnames_o);
    }
    res = PyObject_Vectorcall(
        callable_o, args_o,
        positional_args | PY_VECTORCALL_ARGUMENTS_OFFSET,
        kwnames_o);
    STACKREFS_TO_PYOBJECTS_CLEANUP(args_o);
    assert((res != NULL) ^ (PyErr_Occurred() != NULL));
cleanup:
    PyStackRef_XCLOSE(kwnames);
    // arguments is a pointer into the GC visible stack,
    // so we must NULL out values as we clear them.
    for (int i = total_args-1; i >= 0; i--) {
        _PyStackRef tmp = arguments[i];
        arguments[i] = PyStackRef_NULL;
        PyStackRef_CLOSE(tmp);
    }
    PyStackRef_CLOSE(callable);
    return res;
}

PyObject*
_Py_VectorCallInstrumentation_StackRefSteal(
    _PyStackRef callable,
    _PyStackRef* arguments,
    int total_args,
    _PyStackRef kwnames,
    bool call_instrumentation,
    _PyInterpreterFrame* frame,
    _Py_CODEUNIT* this_instr,
    PyThreadState* tstate)
{
    PyObject* res;
    STACKREFS_TO_PYOBJECTS(arguments, total_args, args_o);
    if (CONVERSION_FAILED(args_o)) {
        res = NULL;
        goto cleanup;
    }
    PyObject* callable_o = PyStackRef_AsPyObjectBorrow(callable);
    PyObject* kwnames_o = PyStackRef_AsPyObjectBorrow(kwnames);
    int positional_args = total_args;
    if (kwnames_o != NULL) {
        positional_args -= (int)PyTuple_GET_SIZE(kwnames_o);
    }
    res = PyObject_Vectorcall(
        callable_o, args_o,
        positional_args | PY_VECTORCALL_ARGUMENTS_OFFSET,
        kwnames_o);
    STACKREFS_TO_PYOBJECTS_CLEANUP(args_o);
    if (call_instrumentation) {
        PyObject* arg = total_args == 0 ?
            &_PyInstrumentation_MISSING : PyStackRef_AsPyObjectBorrow(arguments[0]);
        if (res == NULL) {
            _Py_call_instrumentation_exc2(
                tstate, PY_MONITORING_EVENT_C_RAISE,
                frame, this_instr, callable_o, arg);
        }
        else {
            int err = _Py_call_instrumentation_2args(
                tstate, PY_MONITORING_EVENT_C_RETURN,
                frame, this_instr, callable_o, arg);
            if (err < 0) {
                Py_CLEAR(res);
            }
        }
    }
    assert((res != NULL) ^ (PyErr_Occurred() != NULL));
cleanup:
    PyStackRef_XCLOSE(kwnames);
    // arguments is a pointer into the GC visible stack,
    // so we must NULL out values as we clear them.
    for (int i = total_args - 1; i >= 0; i--) {
        _PyStackRef tmp = arguments[i];
        arguments[i] = PyStackRef_NULL;
        PyStackRef_CLOSE(tmp);
    }
    PyStackRef_CLOSE(callable);
    return res;
}

PyObject *
_Py_BuiltinCallFast_StackRef(
    _PyStackRef callable,
    _PyStackRef *arguments,
    int total_args)
{
    PyObject *res;
    STACKREFS_TO_PYOBJECTS(arguments, total_args, args_o);
    if (CONVERSION_FAILED(args_o)) {
        return NULL;
    }
    PyObject *callable_o = PyStackRef_AsPyObjectBorrow(callable);
    PyCFunction cfunc = PyCFunction_GET_FUNCTION(callable_o);
    res = _PyCFunctionFast_CAST(cfunc)(
        PyCFunction_GET_SELF(callable_o),
        args_o,
        total_args
    );
    STACKREFS_TO_PYOBJECTS_CLEANUP(args_o);
    assert((res != NULL) ^ (PyErr_Occurred() != NULL));
    return res;
}

PyObject *
_Py_BuiltinCallFastWithKeywords_StackRef(
    _PyStackRef callable,
    _PyStackRef *arguments,
    int total_args)
{
    PyObject *res;
    STACKREFS_TO_PYOBJECTS(arguments, total_args, args_o);
    if (CONVERSION_FAILED(args_o)) {
        return NULL;
    }
    PyObject *callable_o = PyStackRef_AsPyObjectBorrow(callable);
    PyCFunctionFastWithKeywords cfunc =
        _PyCFunctionFastWithKeywords_CAST(PyCFunction_GET_FUNCTION(callable_o));
    res = cfunc(PyCFunction_GET_SELF(callable_o), args_o, total_args, NULL);
    STACKREFS_TO_PYOBJECTS_CLEANUP(args_o);
    assert((res != NULL) ^ (PyErr_Occurred() != NULL));
    return res;
}

PyObject *
_PyCallMethodDescriptorFast_StackRef(
    _PyStackRef callable,
    PyCFunctionFast cfunc,
    PyObject *self,
    _PyStackRef *arguments,
    int total_args)
{
    PyObject *res;
    STACKREFS_TO_PYOBJECTS(arguments, total_args, args_o);
    if (CONVERSION_FAILED(args_o)) {
        return NULL;
    }
    assert(self == PyStackRef_AsPyObjectBorrow(arguments[0]));

    res = cfunc(self, (args_o + 1), total_args - 1);
    STACKREFS_TO_PYOBJECTS_CLEANUP(args_o);
    assert((res != NULL) ^ (PyErr_Occurred() != NULL));
    return res;
}

PyObject *
_PyCallMethodDescriptorFastWithKeywords_StackRef(
    _PyStackRef callable,
    PyCFunctionFastWithKeywords cfunc,
    PyObject *self,
    _PyStackRef *arguments,
    int total_args)
{
    PyObject *res;
    STACKREFS_TO_PYOBJECTS(arguments, total_args, args_o);
    if (CONVERSION_FAILED(args_o)) {
        return NULL;
    }
    assert(self == PyStackRef_AsPyObjectBorrow(arguments[0]));

    res = cfunc(self, (args_o + 1), total_args-1, NULL);
    STACKREFS_TO_PYOBJECTS_CLEANUP(args_o);
    assert((res != NULL) ^ (PyErr_Occurred() != NULL));
    return res;
}

PyObject *
_Py_CallBuiltinClass_StackRef(
    _PyStackRef callable,
    _PyStackRef *arguments,
    int total_args)
{
    PyObject *res;
    STACKREFS_TO_PYOBJECTS(arguments, total_args, args_o);
    if (CONVERSION_FAILED(args_o)) {
        return NULL;
    }
    PyTypeObject *tp = (PyTypeObject *)PyStackRef_AsPyObjectBorrow(callable);
    res = tp->tp_vectorcall((PyObject *)tp, args_o, total_args | PY_VECTORCALL_ARGUMENTS_OFFSET, NULL);
    STACKREFS_TO_PYOBJECTS_CLEANUP(args_o);
    assert((res != NULL) ^ (PyErr_Occurred() != NULL));
    return res;
}

PyObject *
_Py_BuildString_StackRefSteal(
    _PyStackRef *arguments,
    int total_args)
{
    PyObject *res;
    STACKREFS_TO_PYOBJECTS(arguments, total_args, args_o);
    if (CONVERSION_FAILED(args_o)) {
        res = NULL;
        goto cleanup;
    }
    res = _PyUnicode_JoinArray(&_Py_STR(empty), args_o, total_args);
    STACKREFS_TO_PYOBJECTS_CLEANUP(args_o);
    assert((res != NULL) ^ (PyErr_Occurred() != NULL));
cleanup:
    // arguments is a pointer into the GC visible stack,
    // so we must NULL out values as we clear them.
    for (int i = total_args-1; i >= 0; i--) {
        _PyStackRef tmp = arguments[i];
        arguments[i] = PyStackRef_NULL;
        PyStackRef_CLOSE(tmp);
    }
    return res;
}

PyObject *
_Py_BuildMap_StackRefSteal(
    _PyStackRef *arguments,
    int half_args)
{
    PyObject *res = _PyDict_FromStackRefsSteal(arguments, half_args);
    assert((res != NULL) ^ (PyErr_Occurred() != NULL));
    return res;
}

_PyStackRef
_Py_LoadAttr_StackRefSteal(
    PyThreadState *tstate, _PyStackRef owner,
    PyObject *name, _PyStackRef *self_or_null)
{
    // Use _PyCStackRefs to ensure that both method and self are visible to
    // the GC. Even though self_or_null is on the evaluation stack, it may be
    // after the stackpointer and therefore not visible to the GC.
    _PyCStackRef method, self;
    _PyThreadState_PushCStackRef(tstate, &method);
    _PyThreadState_PushCStackRef(tstate, &self);
    self.ref = owner;  // steal reference to owner
    // NOTE: method.ref is initialized to PyStackRef_NULL and remains null on
    // error, so we don't need to explicitly use the return code from the call.
    _PyObject_GetMethodStackRef(tstate, &self.ref, name, &method.ref);
    *self_or_null = _PyThreadState_PopCStackRefSteal(tstate, &self);
    return _PyThreadState_PopCStackRefSteal(tstate, &method);
}

#ifdef Py_DEBUG
void
_Py_assert_within_stack_bounds(
    _PyInterpreterFrame *frame, _PyStackRef *stack_pointer,
    const char *filename, int lineno
) {
    if (frame->owner == FRAME_OWNED_BY_INTERPRETER) {
        return;
    }
    int level = (int)(stack_pointer - _PyFrame_Stackbase(frame));
    if (level < 0) {
        printf("Stack underflow (depth = %d) at %s:%d\n", level, filename, lineno);
        fflush(stdout);
        abort();
    }
    int size = _PyFrame_GetCode(frame)->co_stacksize;
    if (level > size) {
        printf("Stack overflow (depth = %d) at %s:%d\n", level, filename, lineno);
        fflush(stdout);
        abort();
    }
}
#ifdef _Py_JIT
void
_Py_jit_assert_within_stack_bounds(
    _PyInterpreterFrame *frame, _PyStackRef *stack_pointer, int lineno
) {
    _Py_assert_within_stack_bounds(frame, stack_pointer, "executor_cases.c.h", lineno);
}
#endif
#endif

int _Py_CheckRecursiveCallPy(
    PyThreadState *tstate)
{
    if (tstate->recursion_headroom) {
        if (tstate->py_recursion_remaining < -50) {
            /* Overflowing while handling an overflow. Give up. */
            Py_FatalError("Cannot recover from Python stack overflow.");
        }
    }
    else {
        if (tstate->py_recursion_remaining <= 0) {
            tstate->recursion_headroom++;
            _PyErr_Format(tstate, PyExc_RecursionError,
                        "maximum recursion depth exceeded");
            tstate->recursion_headroom--;
            return -1;
        }
    }
    return 0;
}

static const _Py_CODEUNIT _Py_INTERPRETER_TRAMPOLINE_INSTRUCTIONS[] = {
    /* Put a NOP at the start, so that the IP points into
    * the code, rather than before it */
    { .op.code = NOP, .op.arg = 0 },
    { .op.code = INTERPRETER_EXIT, .op.arg = 0 },  /* reached on return */
    { .op.code = NOP, .op.arg = 0 },
    { .op.code = INTERPRETER_EXIT, .op.arg = 0 },  /* reached on yield */
    { .op.code = RESUME, .op.arg = RESUME_OPARG_DEPTH1_MASK | RESUME_AT_FUNC_START },
    { .op.code = CACHE, .op.arg = 0 } /* RESUME's CACHE */
};

const _Py_CODEUNIT *_Py_INTERPRETER_TRAMPOLINE_INSTRUCTIONS_PTR = (_Py_CODEUNIT*)&_Py_INTERPRETER_TRAMPOLINE_INSTRUCTIONS;

#ifdef Py_DEBUG
extern void _PyUOpPrint(const _PyUOpInstruction *uop);
#endif


PyObject **
_PyObjectArray_FromStackRefArray(_PyStackRef *input, Py_ssize_t nargs, PyObject **scratch)
{
    PyObject **result;
    if (nargs > MAX_STACKREF_SCRATCH) {
        // +1 in case PY_VECTORCALL_ARGUMENTS_OFFSET is set.
        result = PyMem_Malloc((nargs + 1) * sizeof(PyObject *));
        if (result == NULL) {
            PyErr_NoMemory();
            return NULL;
        }
    }
    else {
        result = scratch;
    }
    result++;
    result[0] = NULL; /* Keep GCC happy */
    for (int i = 0; i < nargs; i++) {
        result[i] = PyStackRef_AsPyObjectBorrow(input[i]);
    }
    return result;
}

void
_PyObjectArray_Free(PyObject **array, PyObject **scratch)
{
    if (array != scratch) {
        PyMem_Free(array);
    }
}

#if _Py_TIER2
// 0 for success, -1  for error.
static int
stop_tracing_and_jit(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    int _is_sys_tracing = (tstate->c_tracefunc != NULL) || (tstate->c_profilefunc != NULL);
    int err = 0;
    if (!_PyErr_Occurred(tstate) && !_is_sys_tracing) {
        err = _PyOptimizer_Optimize(frame, tstate);
    }
    _PyJit_FinalizeTracing(tstate, err);
    return err;
}
#endif

/* _PyEval_EvalFrameDefault is too large to optimize for speed with PGO on MSVC.
 */
#if (defined(_MSC_VER) && \
     (_MSC_VER < 1943) && \
     defined(_Py_USING_PGO))
#define DO_NOT_OPTIMIZE_INTERP_LOOP
#endif

#ifdef DO_NOT_OPTIMIZE_INTERP_LOOP
#  pragma optimize("t", off)
/* This setting is reversed below following _PyEval_EvalFrameDefault */
#endif

#if _Py_TAIL_CALL_INTERP
#include "opcode_targets.h"
#include "generated_cases.c.h"
#endif


_PyStackRef
_PyEval_GetIter(_PyStackRef iterable, _PyStackRef *index_or_null, int yield_from)
{
    PyTypeObject *tp = PyStackRef_TYPE(iterable);
    if (tp->_tp_iteritem != NULL) {
        /* Leave iterable on stack and pushed tagged 0 */
        *index_or_null = PyStackRef_TagInt(0);
        return iterable;
    }
    if (!yield_from) {
        PyObject *fast_dict = _PyType_TryFastInlineIterDict(
            PyStackRef_AsPyObjectBorrow(iterable));
        if (fast_dict != NULL) {
            Py_INCREF(fast_dict);
            _PyEval_TryRecycleBinOpLocal(&iterable);
            PyStackRef_XCLOSE(iterable);
            *index_or_null = PyStackRef_TagInt(0);
            return PyStackRef_FromPyObjectSteal(fast_dict);
        }
    }
    *index_or_null = PyStackRef_NULL;
    if (tp->tp_iter == PyObject_SelfIter) {
        return iterable;
    }
    if (yield_from && tp == &PyCoro_Type) {
        assert(yield_from != GET_ITER_YIELD_FROM);
        if (yield_from == GET_ITER_YIELD_FROM_CORO_CHECK) {
            /* `iterable` is a coroutine and it is used in a 'yield from'
            * expression of a regular generator. */
            PyErr_SetString(PyExc_TypeError,
                            "cannot 'yield from' a coroutine object "
                            "in a non-coroutine generator");
            PyStackRef_CLOSE(iterable);
            return PyStackRef_ERROR;
        }
        return iterable;
    }
    /* Pop iterable, and push iterator then NULL */
    PyObject *iter_o = PyObject_GetIter(PyStackRef_AsPyObjectBorrow(iterable));
    PyStackRef_CLOSE(iterable);
    if (iter_o == NULL) {
        return PyStackRef_ERROR;
    }
    return PyStackRef_FromPyObjectSteal(iter_o);
}

int _PyEval_StoreName(PyThreadState *tstate, _PyStackRef v, PyObject *name, PyObject* ns)
{
    int deletion = PyStackRef_IsNull(v);

    if (ns == NULL) {
        const char *msg = deletion
            ? "no locals found when deleting %R"
            : "no locals found when storing %R";
        _PyErr_Format(tstate, PyExc_SystemError, msg, name);
        return 1;
    }

    if (deletion) {
        int error = PyObject_DelItem(ns, name);
        if (error) {
            _PyEval_FormatExcCheckArg(tstate, PyExc_NameError,
                                    NAME_ERROR_MSG,
                                    name);
        }
        return error;
    }

    PyObject *v_o = PyStackRef_AsPyObjectBorrow(v);
    if (PyDict_CheckExact(ns)) {
        return PyDict_SetItem(ns, name, v_o);
    }

    return PyObject_SetItem(ns, name, v_o);
}

#if (defined(__GNUC__) && __GNUC__ >= 10 && !defined(__clang__)) && defined(__x86_64__)
/*
 * gh-129987: The SLP autovectorizer can cause poor code generation for
 * opcode dispatch in some GCC versions (observed in GCCs 12 through 15,
 * probably caused by https://gcc.gnu.org/bugzilla/show_bug.cgi?id=115777),
 * negating any benefit we get from vectorization elsewhere in the
 * interpreter loop. Disabling it significantly affected older GCC versions
 * (prior to GCC 9, 40% performance drop), so we have to selectively disable
 * it.
 */
#define DONT_SLP_VECTORIZE __attribute__((optimize ("no-tree-slp-vectorize", "no-omit-frame-pointer")))
#else
#define DONT_SLP_VECTORIZE
#endif

#ifdef WITH_DTRACE
static void
dtrace_function_entry(_PyInterpreterFrame *frame)
{
    const char *filename;
    const char *funcname;
    int lineno;

    PyCodeObject *code = _PyFrame_GetCode(frame);
    PyObject *exc = PyErr_GetRaisedException();
    filename = PyUnicode_AsUTF8(code->co_filename);
    funcname = PyUnicode_AsUTF8(code->co_name);
    PyErr_SetRaisedException(exc);
    if (filename == NULL) {
        filename = "<unknown>";
    }
    if (funcname == NULL) {
        funcname = "<unknown>";
    }
    lineno = PyUnstable_InterpreterFrame_GetLine(frame);

    PyDTrace_FUNCTION_ENTRY(filename, funcname, lineno);
}

static void
dtrace_function_return(_PyInterpreterFrame *frame)
{
    const char *filename;
    const char *funcname;
    int lineno;

    PyCodeObject *code = _PyFrame_GetCode(frame);
    PyObject *exc = PyErr_GetRaisedException();
    filename = PyUnicode_AsUTF8(code->co_filename);
    funcname = PyUnicode_AsUTF8(code->co_name);
    PyErr_SetRaisedException(exc);
    if (filename == NULL) {
        filename = "<unknown>";
    }
    if (funcname == NULL) {
        funcname = "<unknown>";
    }
    lineno = PyUnstable_InterpreterFrame_GetLine(frame);

    PyDTrace_FUNCTION_RETURN(filename, funcname, lineno);
}
#endif

PyObject* _Py_HOT_FUNCTION DONT_SLP_VECTORIZE
_PyEval_EvalFrameDefault(PyThreadState *tstate, _PyInterpreterFrame *frame, int throwflag)
{
    _Py_EnsureTstateNotNULL(tstate);
    check_invalid_reentrancy();
    CALL_STAT_INC(pyeval_calls);

#if USE_COMPUTED_GOTOS && !_Py_TAIL_CALL_INTERP
/* Import the static jump table */
#include "opcode_targets.h"
    void **opcode_targets = opcode_targets_table;
#endif

#ifdef Py_STATS
    int lastopcode = 0;
#endif
#if !_Py_TAIL_CALL_INTERP
    uint8_t opcode;    /* Current opcode */
    int oparg;         /* Current opcode argument, if any */
    assert(tstate->current_frame == NULL || tstate->current_frame->stackpointer != NULL);
#if !USE_COMPUTED_GOTOS
    uint8_t tracing_mode = 0;
    uint8_t dispatch_code;
#endif
#endif
    _PyEntryFrame entry;

    if (_Py_EnterRecursiveCallTstate(tstate, "")) {
        assert(frame->owner != FRAME_OWNED_BY_INTERPRETER);
        _PyEval_FrameClearAndPop(tstate, frame);
        return NULL;
    }

    /* Local "register" variables.
     * These are cached values from the frame and code object.  */
    _Py_CODEUNIT *next_instr;
    _PyStackRef *stack_pointer;
    entry.stack[0] = PyStackRef_NULL;
#ifdef Py_STACKREF_DEBUG
    entry.frame.f_funcobj = PyStackRef_None;
#elif defined(Py_DEBUG)
    /* Set these to invalid but identifiable values for debugging. */
    entry.frame.f_funcobj = (_PyStackRef){.bits = 0xaaa0};
    entry.frame.f_locals = (PyObject*)0xaaa1;
    entry.frame.frame_obj = (PyFrameObject*)0xaaa2;
    entry.frame.f_globals = (PyObject*)0xaaa3;
    entry.frame.f_builtins = (PyObject*)0xaaa4;
#endif
    entry.frame.f_executable = PyStackRef_None;
    entry.frame.instr_ptr = (_Py_CODEUNIT *)_Py_INTERPRETER_TRAMPOLINE_INSTRUCTIONS + 1;
    entry.frame.stackpointer = entry.stack;
    entry.frame.owner = FRAME_OWNED_BY_INTERPRETER;
    entry.frame.visited = 0;
    entry.frame.return_offset = 0;
#ifdef Py_DEBUG
    entry.frame.lltrace = 0;
    entry.frame.stackpointer_valid = 1;
#endif
    /* Push frame */
    entry.frame.previous = tstate->current_frame;
    frame->previous = &entry.frame;
    tstate->current_frame = frame;
    entry.frame.localsplus[0] = PyStackRef_NULL;
#ifdef _Py_TIER2
    if (tstate->current_executor != NULL) {
        assert(Py_TYPE(tstate->current_executor) == &_PyUOpExecutor_Type);
        entry.frame.localsplus[0] = PyStackRef_FromPyObjectNew(tstate->current_executor);
        tstate->current_executor = NULL;
    }
#endif

    /* support for generator.throw() */
    if (throwflag) {
        if (_Py_EnterRecursivePy(tstate)) {
            goto early_exit;
        }
#ifdef Py_GIL_DISABLED
        /* Load thread-local bytecode */
        if (frame->tlbc_index != ((_PyThreadStateImpl *)tstate)->tlbc_index) {
            _Py_CODEUNIT *bytecode =
                _PyEval_GetExecutableCode(tstate, _PyFrame_GetCode(frame));
            if (bytecode == NULL) {
                goto early_exit;
            }
            ptrdiff_t off = frame->instr_ptr - _PyFrame_GetBytecode(frame);
            frame->tlbc_index = ((_PyThreadStateImpl *)tstate)->tlbc_index;
            frame->instr_ptr = bytecode + off;
        }
#endif
        /* Because this avoids the RESUME, we need to update instrumentation */
        _Py_Instrument(_PyFrame_GetCode(frame), tstate->interp);
        next_instr = frame->instr_ptr;
        monitor_throw(tstate, frame, next_instr);
        stack_pointer = _PyFrame_GetStackPointer(frame);
        _PyFrame_StackPointerInvalidate(frame);
#if _Py_TAIL_CALL_INTERP
#   if Py_STATS
        return _TAIL_CALL_error(frame, stack_pointer, tstate, next_instr, instruction_funcptr_handler_table, 0, lastopcode);
#   else
        return _TAIL_CALL_error(frame, stack_pointer, tstate, next_instr, instruction_funcptr_handler_table, 0);
#   endif
#else
        goto error;
#endif
    }

#if _Py_TAIL_CALL_INTERP
#   if Py_STATS
        return _TAIL_CALL_start_frame(frame, NULL, tstate, NULL, instruction_funcptr_handler_table, 0, lastopcode);
#   else
        return _TAIL_CALL_start_frame(frame, NULL, tstate, NULL, instruction_funcptr_handler_table, 0);
#   endif
#else
    goto start_frame;
#   include "generated_cases.c.h"
#endif


early_exit:
    _PyEval_FlushBinOpFreeInst();
    assert(_PyErr_Occurred(tstate));
    _Py_LeaveRecursiveCallPy(tstate);
    assert(frame->owner != FRAME_OWNED_BY_INTERPRETER);
    // GH-99729: We need to unlink the frame *before* clearing it:
    _PyInterpreterFrame *dying = frame;
    frame = tstate->current_frame = dying->previous;
    _PyEval_FrameClearAndPop(tstate, dying);
    frame->return_offset = 0;
    assert(frame->owner == FRAME_OWNED_BY_INTERPRETER);
    /* Restore previous frame and exit */
    tstate->current_frame = frame->previous;
    return NULL;
}
#ifdef _Py_TIER2
#ifdef _Py_JIT
_PyJitEntryFuncPtr _Py_jit_entry = _PyJIT_Entry;
#else
_PyJitEntryFuncPtr _Py_jit_entry = _PyTier2Interpreter;
#endif
#endif

#if defined(_Py_TIER2) && !defined(_Py_JIT)

_Py_CODEUNIT *
_PyTier2Interpreter(
    _PyExecutorObject *current_executor, _PyInterpreterFrame *frame,
    _PyStackRef *stack_pointer, PyThreadState *tstate
) {
    const _PyUOpInstruction *next_uop;
    int oparg;
    /* Set up "jit" state after entry from tier 1.
     * This mimics what the jit shim function does. */
    tstate->jit_exit = NULL;
    _PyStackRef _tos_cache0 = PyStackRef_ZERO_BITS;
    _PyStackRef _tos_cache1 = PyStackRef_ZERO_BITS;
    _PyStackRef _tos_cache2 = PyStackRef_ZERO_BITS;
    int current_cached_values = 0;

tier2_start:

    next_uop = current_executor->trace;
    assert(next_uop->opcode == _START_EXECUTOR_r00 + current_cached_values ||
        next_uop->opcode == _COLD_EXIT_r00 + current_cached_values ||
        next_uop->opcode == _COLD_DYNAMIC_EXIT_r00 + current_cached_values);

#undef LOAD_IP
#define LOAD_IP(UNUSED) (void)0

#ifdef Py_STATS
// Disable these macros that apply to Tier 1 stats when we are in Tier 2
#undef STAT_INC
#define STAT_INC(opname, name) ((void)0)
#undef STAT_DEC
#define STAT_DEC(opname, name) ((void)0)
#endif

#undef ENABLE_SPECIALIZATION
#define ENABLE_SPECIALIZATION 0

    uint16_t uopcode;
#ifdef Py_STATS
    int lastuop = 0;
    uint64_t trace_uop_execution_counter = 0;
#endif

    assert(next_uop->opcode == _START_EXECUTOR_r00 ||
        next_uop->opcode == _COLD_EXIT_r00 ||
        next_uop->opcode == _COLD_DYNAMIC_EXIT_r00);
tier2_dispatch:
    for (;;) {
        uopcode = next_uop->opcode;
#ifdef Py_DEBUG
        if (frame->lltrace >= 4) {
            dump_stack(frame, stack_pointer);
            printf("    cache=[");
            dump_cache_item(_tos_cache0, 0, current_cached_values);
            printf(", ");
            dump_cache_item(_tos_cache1, 1, current_cached_values);
            printf(", ");
            dump_cache_item(_tos_cache2, 2, current_cached_values);
            printf("]\n");
            if (next_uop->opcode == _START_EXECUTOR_r00) {
                printf("%4d uop: ", 0);
            }
            else {
                printf("%4d uop: ", (int)(next_uop - current_executor->trace));
            }
            _PyUOpPrint(next_uop);
            printf("\n");
            fflush(stdout);
        }
#endif
        next_uop++;
        OPT_STAT_INC(uops_executed);
        UOP_STAT_INC(uopcode, execution_count);
        UOP_PAIR_INC(uopcode, lastuop);
#ifdef Py_STATS
        trace_uop_execution_counter++;
        ((_PyUOpInstruction  *)next_uop)[-1].execution_count++;
#endif

        switch (uopcode) {

#include "executor_cases.c.h"

            default:
#ifdef Py_DEBUG
            {
                printf("Unknown uop: ");
                _PyUOpPrint(&next_uop[-1]);
                printf(" @ %d\n", (int)(next_uop - current_executor->trace - 1));
                Py_FatalError("Unknown uop");
            }
#else
            Py_UNREACHABLE();
#endif

        }
    }

jump_to_error_target:
#ifdef Py_DEBUG
    if (frame->lltrace >= 2) {
        printf("Error: [UOp ");
        _PyUOpPrint(&next_uop[-1]);
        printf(" @ %d -> %s]\n",
               (int)(next_uop - current_executor->trace - 1),
               _PyOpcode_OpName[frame->instr_ptr->op.code]);
        fflush(stdout);
    }
#endif
    assert(next_uop[-1].format == UOP_FORMAT_JUMP);
    uint16_t target = uop_get_error_target(&next_uop[-1]);
    next_uop = current_executor->trace + target;
    goto tier2_dispatch;

jump_to_jump_target:
    assert(next_uop[-1].format == UOP_FORMAT_JUMP);
    target = uop_get_jump_target(&next_uop[-1]);
    next_uop = current_executor->trace + target;
    goto tier2_dispatch;

}
#endif // _Py_TIER2


#ifdef DO_NOT_OPTIMIZE_INTERP_LOOP
#  pragma optimize("", on)
#endif

#if defined(__GNUC__) || defined(__clang__)
#  pragma GCC diagnostic pop
#elif defined(_MSC_VER) /* MS_WINDOWS */
#  pragma warning(pop)
#endif

static void
format_missing(PyThreadState *tstate, const char *kind,
               PyCodeObject *co, PyObject *names, PyObject *qualname)
{
    int err;
    Py_ssize_t len = PyList_GET_SIZE(names);
    PyObject *name_str, *comma, *tail, *tmp;

    assert(PyList_CheckExact(names));
    assert(len >= 1);
    /* Deal with the joys of natural language. */
    switch (len) {
    case 1:
        name_str = PyList_GET_ITEM(names, 0);
        Py_INCREF(name_str);
        break;
    case 2:
        name_str = PyUnicode_FromFormat("%U and %U",
                                        PyList_GET_ITEM(names, len - 2),
                                        PyList_GET_ITEM(names, len - 1));
        break;
    default:
        tail = PyUnicode_FromFormat(", %U, and %U",
                                    PyList_GET_ITEM(names, len - 2),
                                    PyList_GET_ITEM(names, len - 1));
        if (tail == NULL)
            return;
        /* Chop off the last two objects in the list. This shouldn't actually
           fail, but we can't be too careful. */
        err = PyList_SetSlice(names, len - 2, len, NULL);
        if (err == -1) {
            Py_DECREF(tail);
            return;
        }
        /* Stitch everything up into a nice comma-separated list. */
        comma = PyUnicode_FromString(", ");
        if (comma == NULL) {
            Py_DECREF(tail);
            return;
        }
        tmp = PyUnicode_Join(comma, names);
        Py_DECREF(comma);
        if (tmp == NULL) {
            Py_DECREF(tail);
            return;
        }
        name_str = PyUnicode_Concat(tmp, tail);
        Py_DECREF(tmp);
        Py_DECREF(tail);
        break;
    }
    if (name_str == NULL)
        return;
    _PyErr_Format(tstate, PyExc_TypeError,
                  "%U() missing %zd required %s argument%s: %U",
                  qualname,
                  len,
                  kind,
                  len == 1 ? "" : "s",
                  name_str);
    Py_DECREF(name_str);
}

static void
missing_arguments(PyThreadState *tstate, PyCodeObject *co,
                  Py_ssize_t missing, Py_ssize_t defcount,
                  _PyStackRef *localsplus, PyObject *qualname)
{
    Py_ssize_t i, j = 0;
    Py_ssize_t start, end;
    int positional = (defcount != -1);
    const char *kind = positional ? "positional" : "keyword-only";
    PyObject *missing_names;

    /* Compute the names of the arguments that are missing. */
    missing_names = PyList_New(missing);
    if (missing_names == NULL)
        return;
    if (positional) {
        start = 0;
        end = co->co_argcount - defcount;
    }
    else {
        start = co->co_argcount;
        end = start + co->co_kwonlyargcount;
    }
    for (i = start; i < end; i++) {
        if (PyStackRef_IsNull(localsplus[i])) {
            PyObject *raw = PyTuple_GET_ITEM(co->co_localsplusnames, i);
            PyObject *name = PyObject_Repr(raw);
            if (name == NULL) {
                Py_DECREF(missing_names);
                return;
            }
            PyList_SET_ITEM(missing_names, j++, name);
        }
    }
    assert(j == missing);
    format_missing(tstate, kind, co, missing_names, qualname);
    Py_DECREF(missing_names);
}

static void
too_many_positional(PyThreadState *tstate, PyCodeObject *co,
                    Py_ssize_t given, PyObject *defaults,
                    _PyStackRef *localsplus, PyObject *qualname,
                    int should_suggest_missing_self)
{
    int plural;
    Py_ssize_t kwonly_given = 0;
    Py_ssize_t i;
    PyObject *sig, *kwonly_sig;
    const char *self_hint = "";
    Py_ssize_t co_argcount = co->co_argcount;

    assert((co->co_flags & CO_VARARGS) == 0);
    /* Count missing keyword-only args. */
    for (i = co_argcount; i < co_argcount + co->co_kwonlyargcount; i++) {
        if (PyStackRef_AsPyObjectBorrow(localsplus[i]) != NULL) {
            kwonly_given++;
        }
    }
    Py_ssize_t defcount = defaults == NULL ? 0 : PyTuple_GET_SIZE(defaults);
    if (defcount) {
        Py_ssize_t atleast = co_argcount - defcount;
        plural = 1;
        sig = PyUnicode_FromFormat("from %zd to %zd", atleast, co_argcount);
    }
    else {
        plural = (co_argcount != 1);
        sig = PyUnicode_FromFormat("%zd", co_argcount);
    }
    if (sig == NULL)
        return;
    if (kwonly_given) {
        const char *format = " positional argument%s (and %zd keyword-only argument%s)";
        kwonly_sig = PyUnicode_FromFormat(format,
                                          given != 1 ? "s" : "",
                                          kwonly_given,
                                          kwonly_given != 1 ? "s" : "");
        if (kwonly_sig == NULL) {
            Py_DECREF(sig);
            return;
        }
    }
    else {
        /* This will not fail. */
        kwonly_sig = Py_GetConstant(Py_CONSTANT_EMPTY_STR);
        assert(kwonly_sig != NULL);
    }
    if (should_suggest_missing_self) {
        self_hint = ". Did you forget the 'self' parameter "
                    "in the function definition?";
    }
    _PyErr_Format(tstate, PyExc_TypeError,
                  "%U() takes %U positional argument%s but %zd%U %s given%s",
                  qualname,
                  sig,
                  plural ? "s" : "",
                  given,
                  kwonly_sig,
                  given == 1 && !kwonly_given ? "was" : "were",
                  self_hint
                );
    Py_DECREF(sig);
    Py_DECREF(kwonly_sig);
}

static int
suggest_missing_self(PyFunctionObject *func, PyCodeObject *co,
                     PyObject *first_argument, Py_ssize_t argcount)
{
    /* Missing self shows up as exactly one extra positional argument. */
    if ((co->co_argcount + 1) != argcount) {
        return 0;
    }

    if (first_argument == NULL || PyType_Check(first_argument)) {
        /* When first arg is NULL, it's not really about self.
           If it's a type object, then it's a classmethod. */
        return 0;
    }

    if (co->co_argcount > 0) {
        PyObject *first_parameter_name = PyTuple_GET_ITEM(co->co_localsplusnames, 0);
        /* If the receiver parameter is already declared, another hint would be misleading. */
        if (PyUnicode_CompareWithASCIIString(first_parameter_name, "self") == 0 ||
            PyUnicode_CompareWithASCIIString(first_parameter_name, "cls") == 0)
        {
            return 0;
        }
    }
    /* If the current function matches on the type, it's likely worth adding the hint. */
    PyTypeObject *self_cls = Py_TYPE(first_argument);
    PyFunctionObject *possibly_current_function =
        (PyFunctionObject *)_PyType_Lookup(self_cls, co->co_name);
    return possibly_current_function == func;
}

static int
positional_only_passed_as_keyword(PyThreadState *tstate, PyCodeObject *co,
                                  Py_ssize_t kwcount, PyObject* kwnames,
                                  PyFunctionObject *func)
{
    int posonly_conflicts = 0;
    PyObject* posonly_names = PyList_New(0);
    if (posonly_names == NULL) {
        goto fail;
    }
    for(int k=0; k < co->co_posonlyargcount; k++){
        PyObject* posonly_name = PyTuple_GET_ITEM(co->co_localsplusnames, k);

        for (int k2=0; k2<kwcount; k2++){
            /* Compare the pointers first and fallback to PyObject_RichCompareBool*/
            PyObject* kwname = PyTuple_GET_ITEM(kwnames, k2);
            if (kwname == posonly_name){
                if(PyList_Append(posonly_names, kwname) != 0) {
                    goto fail;
                }
                posonly_conflicts++;
                continue;
            }

            int cmp = PyObject_RichCompareBool(posonly_name, kwname, Py_EQ);

            if ( cmp > 0) {
                if(PyList_Append(posonly_names, kwname) != 0) {
                    goto fail;
                }
                posonly_conflicts++;
            } else if (cmp < 0) {
                goto fail;
            }

        }
    }
    if (posonly_conflicts) {
        PyObject* comma = PyUnicode_FromString(", ");
        if (comma == NULL) {
            goto fail;
        }
        PyObject* error_names = PyUnicode_Join(comma, posonly_names);
        Py_DECREF(comma);
        if (error_names == NULL) {
            goto fail;
        }
        _PyErr_Format(tstate, PyExc_TypeError,
                      "%U() got some positional-only arguments passed"
                      " as keyword arguments: '%U'",
                      FT_ATOMIC_LOAD_PTR_ACQUIRE(func->func_qualname),
                      error_names);
        Py_DECREF(error_names);
        goto fail;
    }

    Py_DECREF(posonly_names);
    return 0;

fail:
    Py_XDECREF(posonly_names);
    return 1;

}

static int
initialize_locals(PyThreadState *tstate, PyFunctionObject *func,
    _PyStackRef *localsplus, _PyStackRef const *args,
    Py_ssize_t argcount, PyObject *kwnames)
{
    PyCodeObject *co = (PyCodeObject*)func->func_code;
    const Py_ssize_t total_args = co->co_argcount + co->co_kwonlyargcount;
    /* Create a dictionary for keyword parameters (**kwags) */
    PyObject *kwdict;
    Py_ssize_t i;
    PyObject *first_argument = NULL;
    if (co->co_flags & CO_VARKEYWORDS) {
        kwdict = PyDict_New();
        if (kwdict == NULL) {
            goto fail_pre_positional;
        }
        i = total_args;
        if (co->co_flags & CO_VARARGS) {
            i++;
        }
        assert(PyStackRef_IsNull(localsplus[i]));
        localsplus[i] = PyStackRef_FromPyObjectSteal(kwdict);
    }
    else {
        kwdict = NULL;
    }

    if (argcount > co->co_argcount && !(co->co_flags & CO_VARARGS)) {
        first_argument = PyStackRef_AsPyObjectNew(args[0]);
    }

    /* Copy all positional arguments into local variables */
    Py_ssize_t j, n;
    if (argcount > co->co_argcount) {
        n = co->co_argcount;
    }
    else {
        n = argcount;
    }
    for (j = 0; j < n; j++) {
        assert(PyStackRef_IsNull(localsplus[j]));
        localsplus[j] = args[j];
    }

    /* Pack other positional arguments into the *args argument */
    if (co->co_flags & CO_VARARGS) {
        PyObject *u = NULL;
        if (argcount == n) {
            u = (PyObject *)&_Py_SINGLETON(tuple_empty);
        }
        else {
            u = _PyTuple_FromStackRefStealOnSuccess(args + n, argcount - n);
            if (u == NULL) {
                for (Py_ssize_t i = n; i < argcount; i++) {
                    PyStackRef_CLOSE(args[i]);
                }
            }
        }
        if (u == NULL) {
            goto fail_post_positional;
        }
        assert(PyStackRef_AsPyObjectBorrow(localsplus[total_args]) == NULL);
        localsplus[total_args] = PyStackRef_FromPyObjectSteal(u);
    }
    else if (argcount > n) {
        /* Too many positional args. Error is reported later */
        for (j = n; j < argcount; j++) {
            PyStackRef_CLOSE(args[j]);
        }
    }

    /* Handle keyword arguments */
    if (kwnames != NULL) {
        Py_ssize_t kwcount = PyTuple_GET_SIZE(kwnames);
        for (i = 0; i < kwcount; i++) {
            PyObject **co_varnames;
            PyObject *keyword = PyTuple_GET_ITEM(kwnames, i);
            _PyStackRef value_stackref = args[i+argcount];
            Py_ssize_t j;

            if (keyword == NULL || !PyUnicode_Check(keyword)) {
                _PyErr_Format(tstate, PyExc_TypeError,
                              "%U() keywords must be strings",
                              FT_ATOMIC_LOAD_PTR_ACQUIRE(func->func_qualname));
                goto kw_fail;
            }

            /* Speed hack: do raw pointer compares. As names are
            normally interned this should almost always hit. */
            co_varnames = ((PyTupleObject *)(co->co_localsplusnames))->ob_item;
            for (j = co->co_posonlyargcount; j < total_args; j++) {
                PyObject *varname = co_varnames[j];
                if (varname == keyword) {
                    goto kw_found;
                }
            }

            /* Slow fallback, just in case */
            for (j = co->co_posonlyargcount; j < total_args; j++) {
                PyObject *varname = co_varnames[j];
                int cmp = PyObject_RichCompareBool( keyword, varname, Py_EQ);
                if (cmp > 0) {
                    goto kw_found;
                }
                else if (cmp < 0) {
                    goto kw_fail;
                }
            }

            assert(j >= total_args);
            if (kwdict == NULL) {

                if (co->co_posonlyargcount
                    && positional_only_passed_as_keyword(tstate, co,
                                                        kwcount, kwnames,
                                                        func))
                {
                    goto kw_fail;
                }

                PyObject* suggestion_keyword = NULL;
                if (total_args > co->co_posonlyargcount) {
                    PyObject* possible_keywords = PyList_New(total_args - co->co_posonlyargcount);

                    if (!possible_keywords) {
                        PyErr_Clear();
                    } else {
                        for (Py_ssize_t k = co->co_posonlyargcount; k < total_args; k++) {
                            PyList_SET_ITEM(possible_keywords, k - co->co_posonlyargcount, co_varnames[k]);
                        }

                        suggestion_keyword = _Py_CalculateSuggestions(possible_keywords, keyword);
                        Py_DECREF(possible_keywords);
                    }
                }

                PyObject *qualname = FT_ATOMIC_LOAD_PTR_ACQUIRE(func->func_qualname);
                if (suggestion_keyword) {
                    _PyErr_Format(tstate, PyExc_TypeError,
                                "%U() got an unexpected keyword argument '%S'. Did you mean '%S'?",
                                qualname, keyword, suggestion_keyword);
                    Py_DECREF(suggestion_keyword);
                } else {
                    _PyErr_Format(tstate, PyExc_TypeError,
                                "%U() got an unexpected keyword argument '%S'",
                                qualname, keyword);
                }

                goto kw_fail;
            }

            if (PyDict_SetItem(kwdict, keyword, PyStackRef_AsPyObjectBorrow(value_stackref)) == -1) {
                goto kw_fail;
            }
            PyStackRef_CLOSE(value_stackref);
            continue;

        kw_fail:
            for (;i < kwcount; i++) {
                PyStackRef_CLOSE(args[i+argcount]);
            }
            goto fail_post_args;

        kw_found:
            if (PyStackRef_AsPyObjectBorrow(localsplus[j]) != NULL) {
                _PyErr_Format(tstate, PyExc_TypeError,
                              "%U() got multiple values for argument '%S'",
                              FT_ATOMIC_LOAD_PTR_ACQUIRE(func->func_qualname),
                              keyword);
                goto kw_fail;
            }
            localsplus[j] = value_stackref;
        }
    }

    /* Check the number of positional arguments */
    if ((argcount > co->co_argcount) && !(co->co_flags & CO_VARARGS)) {
        int missing_self_hint = suggest_missing_self(func, co, first_argument, argcount);
        too_many_positional(tstate, co, argcount, func->func_defaults, localsplus,
                            FT_ATOMIC_LOAD_PTR_ACQUIRE(func->func_qualname),
                            missing_self_hint);
        goto fail_post_args;
    }

    /* Add missing positional arguments (copy default values from defs) */
    if (argcount < co->co_argcount) {
        Py_ssize_t defcount = func->func_defaults == NULL ? 0 : PyTuple_GET_SIZE(func->func_defaults);
        Py_ssize_t m = co->co_argcount - defcount;
        Py_ssize_t missing = 0;
        for (i = argcount; i < m; i++) {
            if (PyStackRef_IsNull(localsplus[i])) {
                missing++;
            }
        }
        if (missing) {
            missing_arguments(tstate, co, missing, defcount, localsplus,
                              FT_ATOMIC_LOAD_PTR_ACQUIRE(func->func_qualname));
            goto fail_post_args;
        }
        if (n > m)
            i = n - m;
        else
            i = 0;
        if (defcount) {
            PyObject **defs = &PyTuple_GET_ITEM(func->func_defaults, 0);
            for (; i < defcount; i++) {
                if (PyStackRef_AsPyObjectBorrow(localsplus[m+i]) == NULL) {
                    PyObject *def = defs[i];
                    localsplus[m+i] = PyStackRef_FromPyObjectNew(def);
                }
            }
        }
    }

    /* Add missing keyword arguments (copy default values from kwdefs) */
    if (co->co_kwonlyargcount > 0) {
        Py_ssize_t missing = 0;
        for (i = co->co_argcount; i < total_args; i++) {
            if (PyStackRef_AsPyObjectBorrow(localsplus[i]) != NULL)
                continue;
            PyObject *varname = PyTuple_GET_ITEM(co->co_localsplusnames, i);
            if (func->func_kwdefaults != NULL) {
                PyObject *def;
                if (PyDict_GetItemRef(func->func_kwdefaults, varname, &def) < 0) {
                    goto fail_post_args;
                }
                if (def) {
                    localsplus[i] = PyStackRef_FromPyObjectSteal(def);
                    continue;
                }
            }
            missing++;
        }
        if (missing) {
            missing_arguments(tstate, co, missing, -1, localsplus,
                              FT_ATOMIC_LOAD_PTR_ACQUIRE(func->func_qualname));
            goto fail_post_args;
        }
    }
    Py_XDECREF(first_argument);
    return 0;

fail_pre_positional:
    for (j = 0; j < argcount; j++) {
        PyStackRef_CLOSE(args[j]);
    }
    /* fall through */
fail_post_positional:
    if (kwnames) {
        Py_ssize_t kwcount = PyTuple_GET_SIZE(kwnames);
        for (j = argcount; j < argcount+kwcount; j++) {
            PyStackRef_CLOSE(args[j]);
        }
    }
    /* fall through */
fail_post_args:
    Py_XDECREF(first_argument);
    return -1;
}

static void
clear_thread_frame(PyThreadState *tstate, _PyInterpreterFrame * frame)
{
    assert(frame->owner == FRAME_OWNED_BY_THREAD);
    // Make sure that this is, indeed, the top frame. We can't check this in
    // _PyThreadState_PopFrame, since f_code is already cleared at that point:
    assert((PyObject **)frame + _PyFrame_GetCode(frame)->co_framesize ==
        tstate->datastack_top);
    assert(frame->frame_obj == NULL || frame->frame_obj->f_frame == frame);
    _PyFrame_ClearExceptCode(frame);
    PyStackRef_CLEAR(frame->f_executable);
    _PyThreadState_PopFrame(tstate, frame);
}

static void
clear_gen_frame(PyThreadState *tstate, _PyInterpreterFrame * frame)
{
    assert(frame->owner == FRAME_OWNED_BY_GENERATOR);
    PyGenObject *gen = _PyGen_GetGeneratorFromFrame(frame);
    bool unshared_local = _PyObject_IsUnsharedLocal((PyObject *)gen);
#ifdef Py_GIL_DISABLED
    if (unshared_local) {
        gen->gi_frame_state = FRAME_CLEARED;
    }
    else {
        FT_ATOMIC_STORE_INT8_RELEASE(gen->gi_frame_state, FRAME_CLEARED);
    }
#else
    gen->gi_frame_state = FRAME_CLEARED;
#endif
    assert(tstate->exc_info == &gen->gi_exc_state);
    tstate->exc_info = gen->gi_exc_state.previous_item;
    gen->gi_exc_state.previous_item = NULL;
    frame->previous = NULL;
    if (unshared_local) {
        assert(frame->frame_obj == NULL || frame->frame_obj->f_frame == frame);
        _PyFrame_ClearExceptCode(frame);
    }
    else {
        Py_BEGIN_CRITICAL_SECTION(gen);
        assert(frame->frame_obj == NULL || frame->frame_obj->f_frame == frame);
        _PyFrame_ClearExceptCode(frame);
        Py_END_CRITICAL_SECTION();
    }
    _PyErr_ClearExcState(&gen->gi_exc_state);
    // gh-143939: There must not be any escaping calls between setting
    // the generator return kind and returning from _PyEval_EvalFrame.
    ((_PyThreadStateImpl *)tstate)->generator_return_kind = GENERATOR_RETURN;
}

void
_PyEval_FrameClearAndPop(PyThreadState *tstate, _PyInterpreterFrame * frame)
{
    // By this point, tstate->current_frame is already set to the parent frame.
    _PyThreadState_UpdateLastProfiledFrame(tstate, frame, tstate->current_frame);

    if (frame->owner == FRAME_OWNED_BY_THREAD) {
        clear_thread_frame(tstate, frame);
    }
    else {
        clear_gen_frame(tstate, frame);
    }
}

/* Consumes references to func, locals and all the args */
_PyInterpreterFrame *
_PyEvalFramePushAndInit(PyThreadState *tstate, _PyStackRef func,
                        PyObject *locals, _PyStackRef const* args,
                        size_t argcount, PyObject *kwnames, _PyInterpreterFrame *previous)
{
    PyFunctionObject *func_obj = (PyFunctionObject *)PyStackRef_AsPyObjectBorrow(func);
    PyCodeObject * code = (PyCodeObject *)func_obj->func_code;
    CALL_STAT_INC(frames_pushed);
    _PyInterpreterFrame *frame = _PyThreadState_PushFrame(tstate, code->co_framesize);
    if (frame == NULL) {
        goto fail;
    }
    _PyFrame_Initialize(tstate, frame, func, locals, code, 0, previous);
    if (initialize_locals(tstate, func_obj, frame->localsplus, args, argcount, kwnames)) {
        assert(frame->owner == FRAME_OWNED_BY_THREAD);
        _PyThreadState_UpdateLastProfiledFrame(tstate, frame, tstate->current_frame);
        clear_thread_frame(tstate, frame);
        return NULL;
    }
    return frame;
fail:
    /* Consume the references */
    PyStackRef_CLOSE(func);
    Py_XDECREF(locals);
    for (size_t i = 0; i < argcount; i++) {
        PyStackRef_CLOSE(args[i]);
    }
    if (kwnames) {
        Py_ssize_t kwcount = PyTuple_GET_SIZE(kwnames);
        for (Py_ssize_t i = 0; i < kwcount; i++) {
            PyStackRef_CLOSE(args[i+argcount]);
        }
    }
    PyErr_NoMemory();
    return NULL;
}

/* Same as _PyEvalFramePushAndInit but takes an args tuple and kwargs dict.
   Steals references to func, callargs and kwargs.
*/
_PyInterpreterFrame *
_PyEvalFramePushAndInit_Ex(PyThreadState *tstate, _PyStackRef func,
    PyObject *locals, Py_ssize_t nargs, PyObject *callargs, PyObject *kwargs, _PyInterpreterFrame *previous)
{
    bool has_dict = (kwargs != NULL && PyDict_GET_SIZE(kwargs) > 0);
    PyObject *kwnames = NULL;
    _PyStackRef *newargs;
    PyObject *const *object_array = NULL;
    _PyStackRef stack_array[8] = {0};
    if (has_dict) {
        object_array = _PyStack_UnpackDict(tstate, _PyTuple_ITEMS(callargs), nargs, kwargs, &kwnames);
        if (object_array == NULL) {
            PyStackRef_CLOSE(func);
            goto error;
        }
        size_t nkwargs = PyDict_GET_SIZE(kwargs);
        assert(sizeof(PyObject *) == sizeof(_PyStackRef));
        newargs = (_PyStackRef *)object_array;
        /* Positional args are borrowed from callargs tuple, need new reference */
        for (Py_ssize_t i = 0; i < nargs; i++) {
            newargs[i] = PyStackRef_FromPyObjectNew(object_array[i]);
        }
        /* Keyword args are owned by _PyStack_UnpackDict, steal them */
        for (size_t i = 0; i < nkwargs; i++) {
            newargs[nargs + i] = PyStackRef_FromPyObjectSteal(object_array[nargs + i]);
        }
    }
    else {
        if (nargs <= 8) {
            newargs = stack_array;
        }
        else {
            newargs = PyMem_Malloc(sizeof(_PyStackRef) *nargs);
            if (newargs == NULL) {
                PyErr_NoMemory();
                PyStackRef_CLOSE(func);
                goto error;
            }
        }
        /* We need to create a new reference for all our args since the new frame steals them. */
        for (Py_ssize_t i = 0; i < nargs; i++) {
            newargs[i] = PyStackRef_FromPyObjectNew(PyTuple_GET_ITEM(callargs, i));
        }
    }
    _PyInterpreterFrame *new_frame = _PyEvalFramePushAndInit(
        tstate, func, locals,
        newargs, nargs, kwnames, previous
    );
    if (has_dict) {
        _PyStack_UnpackDict_FreeNoDecRef(object_array, kwnames);
    }
    else if (nargs > 8) {
       PyMem_Free((void *)newargs);
    }
    /* No need to decref func here because the reference has been stolen by
       _PyEvalFramePushAndInit.
    */
    Py_DECREF(callargs);
    Py_XDECREF(kwargs);
    return new_frame;
error:
    Py_DECREF(callargs);
    Py_XDECREF(kwargs);
    return NULL;
}

PyObject *
_PyEval_Vector(PyThreadState *tstate, PyFunctionObject *func,
               PyObject *locals,
               PyObject* const* args, size_t argcount,
               PyObject *kwnames)
{
    size_t total_args = argcount;
    if (kwnames) {
        total_args += PyTuple_GET_SIZE(kwnames);
    }
    _PyStackRef stack_array[8] = {0};
    _PyStackRef *arguments;
    if (total_args <= 8) {
        arguments = stack_array;
    }
    else {
        arguments = PyMem_Malloc(sizeof(_PyStackRef) * total_args);
        if (arguments == NULL) {
            return PyErr_NoMemory();
        }
    }
    /* _PyEvalFramePushAndInit consumes the references
     * to func, locals and all its arguments */
    Py_XINCREF(locals);
    for (size_t i = 0; i < argcount; i++) {
        arguments[i] = PyStackRef_FromPyObjectNew(args[i]);
    }
    if (kwnames) {
        Py_ssize_t kwcount = PyTuple_GET_SIZE(kwnames);
        for (Py_ssize_t i = 0; i < kwcount; i++) {
            arguments[i+argcount] = PyStackRef_FromPyObjectNew(args[i+argcount]);
        }
    }
    _PyInterpreterFrame *frame = _PyEvalFramePushAndInit(
        tstate, PyStackRef_FromPyObjectNew(func), locals,
        arguments, argcount, kwnames, NULL);
    if (total_args > 8) {
        PyMem_Free(arguments);
    }
    if (frame == NULL) {
        return NULL;
    }
    EVAL_CALL_STAT_INC(EVAL_CALL_VECTOR);
    return _PyEval_EvalFrame(tstate, frame, 0);
}

/* Legacy API */
PyObject *
PyEval_EvalCodeEx(PyObject *_co, PyObject *globals, PyObject *locals,
                  PyObject *const *args, int argcount,
                  PyObject *const *kws, int kwcount,
                  PyObject *const *defs, int defcount,
                  PyObject *kwdefs, PyObject *closure)
{
    PyThreadState *tstate = _PyThreadState_GET();
    PyObject *res = NULL;
    PyObject *defaults = PyTuple_FromArray(defs, defcount);
    if (defaults == NULL) {
        return NULL;
    }
    PyObject *builtins = _PyDict_LoadBuiltinsFromGlobals(globals);
    if (builtins == NULL) {
        Py_DECREF(defaults);
        return NULL;
    }
    if (locals == NULL) {
        locals = globals;
    }
    PyObject *kwnames = NULL;
    PyObject *const *allargs;
    PyObject **newargs = NULL;
    PyFunctionObject *func = NULL;
    if (kwcount == 0) {
        allargs = args;
    }
    else {
        kwnames = PyTuple_New(kwcount);
        if (kwnames == NULL) {
            goto fail;
        }
        newargs = PyMem_Malloc(sizeof(PyObject *)*(kwcount+argcount));
        if (newargs == NULL) {
            goto fail;
        }
        for (int i = 0; i < argcount; i++) {
            newargs[i] = args[i];
        }
        for (int i = 0; i < kwcount; i++) {
            PyTuple_SET_ITEM(kwnames, i, Py_NewRef(kws[2*i]));
            newargs[argcount+i] = kws[2*i+1];
        }
        allargs = newargs;
    }
    PyFrameConstructor constr = {
        .fc_globals = globals,
        .fc_builtins = builtins,
        .fc_name = ((PyCodeObject *)_co)->co_name,
        .fc_qualname = ((PyCodeObject *)_co)->co_name,
        .fc_code = _co,
        .fc_defaults = defaults,
        .fc_kwdefaults = kwdefs,
        .fc_closure = closure
    };
    func = _PyFunction_FromConstructor(&constr);
    if (func == NULL) {
        goto fail;
    }
    EVAL_CALL_STAT_INC(EVAL_CALL_LEGACY);
    res = _PyEval_Vector(tstate, func, locals,
                         allargs, argcount,
                         kwnames);
fail:
    Py_XDECREF(func);
    Py_XDECREF(kwnames);
    PyMem_Free(newargs);
    _Py_DECREF_BUILTINS(builtins);
    Py_DECREF(defaults);
    return res;
}

/* Logic for matching an exception in an except* clause (too
   complicated for inlining).
*/

int
_PyEval_ExceptionGroupMatch(_PyInterpreterFrame *frame, PyObject* exc_value,
                            PyObject *match_type, PyObject **match, PyObject **rest)
{
    if (Py_IsNone(exc_value)) {
        *match = Py_NewRef(Py_None);
        *rest = Py_NewRef(Py_None);
        return 0;
    }
    assert(PyExceptionInstance_Check(exc_value));

    if (PyErr_GivenExceptionMatches(exc_value, match_type)) {
        /* Full match of exc itself */
        bool is_eg = _PyBaseExceptionGroup_Check(exc_value);
        if (is_eg) {
            *match = Py_NewRef(exc_value);
        }
        else {
            /* naked exception - wrap it */
            PyObject *excs = PyTuple_Pack(1, exc_value);
            if (excs == NULL) {
                return -1;
            }
            PyObject *wrapped = _PyExc_CreateExceptionGroup("", excs);
            Py_DECREF(excs);
            if (wrapped == NULL) {
                return -1;
            }
            PyFrameObject *f = _PyFrame_GetFrameObject(frame);
            if (f == NULL) {
                Py_DECREF(wrapped);
                return -1;
            }

            PyObject *tb = _PyTraceBack_FromFrame(NULL, f);
            if (tb == NULL) {
                Py_DECREF(wrapped);
                return -1;
            }
            PyException_SetTraceback(wrapped, tb);
            Py_DECREF(tb);

            *match = wrapped;
        }
        *rest = Py_NewRef(Py_None);
        return 0;
    }

    /* exc_value does not match match_type.
     * Check for partial match if it's an exception group.
     */
    if (_PyBaseExceptionGroup_Check(exc_value)) {
        PyObject *pair = PyObject_CallMethod(exc_value, "split", "(O)",
                                             match_type);
        if (pair == NULL) {
            return -1;
        }

        if (!PyTuple_CheckExact(pair)) {
            PyErr_Format(PyExc_TypeError,
                         "%.200s.split must return a tuple, not %.200s",
                         Py_TYPE(exc_value)->tp_name, Py_TYPE(pair)->tp_name);
            Py_DECREF(pair);
            return -1;
        }

        // allow tuples of length > 2 for backwards compatibility
        if (PyTuple_GET_SIZE(pair) < 2) {
            PyErr_Format(PyExc_TypeError,
                         "%.200s.split must return a 2-tuple, "
                         "got tuple of size %zd",
                         Py_TYPE(exc_value)->tp_name, PyTuple_GET_SIZE(pair));
            Py_DECREF(pair);
            return -1;
        }

        *match = Py_NewRef(PyTuple_GET_ITEM(pair, 0));
        *rest = Py_NewRef(PyTuple_GET_ITEM(pair, 1));
        Py_DECREF(pair);
        return 0;
    }
    /* no match */
    *match = Py_NewRef(Py_None);
    *rest = Py_NewRef(exc_value);
    return 0;
}

/* Iterate v argcnt times and store the results on the stack (via decreasing
   sp).  Return 1 for success, 0 if error.

   If argcntafter == -1, do a simple unpack. If it is >= 0, do an unpack
   with a variable target.
*/

int
_PyEval_UnpackIterableStackRef(PyThreadState *tstate, PyObject *v,
                       int argcnt, int argcntafter, _PyStackRef *sp)
{
    int i = 0, j = 0;
    Py_ssize_t ll = 0;
    PyObject *it;  /* iter(v) */
    PyObject *w;
    PyObject *l = NULL; /* variable list */
    assert(v != NULL);

    it = PyObject_GetIter(v);
    if (it == NULL) {
        if (_PyErr_ExceptionMatches(tstate, PyExc_TypeError) &&
            Py_TYPE(v)->tp_iter == NULL && !PySequence_Check(v))
        {
            _PyErr_Format(tstate, PyExc_TypeError,
                          "cannot unpack non-iterable %.200s object",
                          Py_TYPE(v)->tp_name);
        }
        return 0;
    }

    for (; i < argcnt; i++) {
        w = PyIter_Next(it);
        if (w == NULL) {
            /* Iterator done, via error or exhaustion. */
            if (!_PyErr_Occurred(tstate)) {
                if (argcntafter == -1) {
                    _PyErr_Format(tstate, PyExc_ValueError,
                                  "not enough values to unpack "
                                  "(expected %d, got %d)",
                                  argcnt, i);
                }
                else {
                    _PyErr_Format(tstate, PyExc_ValueError,
                                  "not enough values to unpack "
                                  "(expected at least %d, got %d)",
                                  argcnt + argcntafter, i);
                }
            }
            goto Error;
        }
        *--sp = PyStackRef_FromPyObjectSteal(w);
    }

    if (argcntafter == -1) {
        /* We better have exhausted the iterator now. */
        w = PyIter_Next(it);
        if (w == NULL) {
            if (_PyErr_Occurred(tstate))
                goto Error;
            Py_DECREF(it);
            return 1;
        }
        Py_DECREF(w);

        if (PyList_CheckExact(v) || PyTuple_CheckExact(v)
              || PyDict_CheckExact(v)) {
            ll = PyDict_CheckExact(v) ? PyDict_Size(v) : Py_SIZE(v);
            if (ll > argcnt) {
                _PyErr_Format(tstate, PyExc_ValueError,
                              "too many values to unpack (expected %d, got %zd)",
                              argcnt, ll);
                goto Error;
            }
        }
        _PyErr_Format(tstate, PyExc_ValueError,
                      "too many values to unpack (expected %d)",
                      argcnt);
        goto Error;
    }

    l = PySequence_List(it);
    if (l == NULL)
        goto Error;
    *--sp = PyStackRef_FromPyObjectSteal(l);
    i++;

    ll = PyList_GET_SIZE(l);
    if (ll < argcntafter) {
        _PyErr_Format(tstate, PyExc_ValueError,
            "not enough values to unpack (expected at least %d, got %zd)",
            argcnt + argcntafter, argcnt + ll);
        goto Error;
    }

    /* Pop the "after-variable" args off the list. */
    for (j = argcntafter; j > 0; j--, i++) {
        *--sp = PyStackRef_FromPyObjectSteal(PyList_GET_ITEM(l, ll - j));
    }
    /* Resize the list. */
    Py_SET_SIZE(l, ll - argcntafter);
    Py_DECREF(it);
    return 1;

Error:
    for (; i > 0; i--, sp++) {
        PyStackRef_CLOSE(*sp);
    }
    Py_XDECREF(it);
    return 0;
}



void
_PyEval_MonitorRaise(PyThreadState *tstate, _PyInterpreterFrame *frame,
              _Py_CODEUNIT *instr)
{
    if (no_tools_for_local_event(tstate, frame, PY_MONITORING_EVENT_RAISE)) {
        return;
    }
    do_monitor_exc(tstate, frame, instr, PY_MONITORING_EVENT_RAISE);
}

bool
_PyEval_NoToolsForUnwind(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    return no_tools_for_local_event(tstate, frame, PY_MONITORING_EVENT_PY_UNWIND);
}


void
PyThreadState_EnterTracing(PyThreadState *tstate)
{
    assert(tstate->tracing >= 0);
    tstate->tracing++;
}

void
PyThreadState_LeaveTracing(PyThreadState *tstate)
{
    assert(tstate->tracing > 0);
    tstate->tracing--;
}


PyObject*
_PyEval_CallTracing(PyObject *func, PyObject *args)
{
    // Save and disable tracing
    PyThreadState *tstate = _PyThreadState_GET();
    int save_tracing = tstate->tracing;
    tstate->tracing = 0;

    // Call the tracing function
    PyObject *result = PyObject_Call(func, args, NULL);

    // Restore tracing
    tstate->tracing = save_tracing;
    return result;
}

void
PyEval_SetProfile(Py_tracefunc func, PyObject *arg)
{
    PyThreadState *tstate = _PyThreadState_GET();
    if (_PyEval_SetProfile(tstate, func, arg) < 0) {
        /* Log _PySys_Audit() error */
        PyErr_FormatUnraisable("Exception ignored in PyEval_SetProfile");
    }
}

void
PyEval_SetProfileAllThreads(Py_tracefunc func, PyObject *arg)
{
    PyInterpreterState *interp = _PyInterpreterState_GET();
    if (_PyEval_SetProfileAllThreads(interp, func, arg) < 0) {
        /* Log _PySys_Audit() error */
        PyErr_FormatUnraisable("Exception ignored in PyEval_SetProfileAllThreads");
    }
}

void
PyEval_SetTrace(Py_tracefunc func, PyObject *arg)
{
    PyThreadState *tstate = _PyThreadState_GET();
    if (_PyEval_SetTrace(tstate, func, arg) < 0) {
        /* Log _PySys_Audit() error */
        PyErr_FormatUnraisable("Exception ignored in PyEval_SetTrace");
    }
}

void
PyEval_SetTraceAllThreads(Py_tracefunc func, PyObject *arg)
{
    PyInterpreterState *interp = _PyInterpreterState_GET();
    if (_PyEval_SetTraceAllThreads(interp, func, arg) < 0) {
        /* Log _PySys_Audit() error */
        PyErr_FormatUnraisable("Exception ignored in PyEval_SetTraceAllThreads");
    }
}

int
_PyEval_SetCoroutineOriginTrackingDepth(int depth)
{
    PyThreadState *tstate = _PyThreadState_GET();
    if (depth < 0) {
        _PyErr_SetString(tstate, PyExc_ValueError, "depth must be >= 0");
        return -1;
    }
    tstate->coroutine_origin_tracking_depth = depth;
    return 0;
}


int
_PyEval_GetCoroutineOriginTrackingDepth(void)
{
    PyThreadState *tstate = _PyThreadState_GET();
    return tstate->coroutine_origin_tracking_depth;
}

int
_PyEval_SetAsyncGenFirstiter(PyObject *firstiter)
{
    PyThreadState *tstate = _PyThreadState_GET();

    if (_PySys_Audit(tstate, "sys.set_asyncgen_hook_firstiter", NULL) < 0) {
        return -1;
    }

    Py_XSETREF(tstate->async_gen_firstiter, Py_XNewRef(firstiter));
    return 0;
}

PyObject *
_PyEval_GetAsyncGenFirstiter(void)
{
    PyThreadState *tstate = _PyThreadState_GET();
    return tstate->async_gen_firstiter;
}

int
_PyEval_SetAsyncGenFinalizer(PyObject *finalizer)
{
    PyThreadState *tstate = _PyThreadState_GET();

    if (_PySys_Audit(tstate, "sys.set_asyncgen_hook_finalizer", NULL) < 0) {
        return -1;
    }

    Py_XSETREF(tstate->async_gen_finalizer, Py_XNewRef(finalizer));
    return 0;
}

PyObject *
_PyEval_GetAsyncGenFinalizer(void)
{
    PyThreadState *tstate = _PyThreadState_GET();
    return tstate->async_gen_finalizer;
}

_PyInterpreterFrame *
_PyEval_GetFrame(void)
{
    PyThreadState *tstate = _PyThreadState_GET();
    return _PyThreadState_GetFrame(tstate);
}

PyFrameObject *
PyEval_GetFrame(void)
{
    _PyInterpreterFrame *frame = _PyEval_GetFrame();
    if (frame == NULL) {
        return NULL;
    }
    PyFrameObject *f = _PyFrame_GetFrameObject(frame);
    if (f == NULL) {
        PyErr_Clear();
    }
    return f;
}

PyObject *
_PyEval_GetBuiltins(PyThreadState *tstate)
{
    _PyInterpreterFrame *frame = _PyThreadState_GetFrame(tstate);
    if (frame != NULL) {
        return frame->f_builtins;
    }
    return tstate->interp->builtins;
}

PyObject *
PyEval_GetBuiltins(void)
{
    PyThreadState *tstate = _PyThreadState_GET();
    return _PyEval_GetBuiltins(tstate);
}

/* Convenience function to get a builtin from its name */
PyObject *
_PyEval_GetBuiltin(PyObject *name)
{
    PyObject *attr;
    if (PyMapping_GetOptionalItem(PyEval_GetBuiltins(), name, &attr) == 0) {
        PyErr_SetObject(PyExc_AttributeError, name);
    }
    return attr;
}

PyObject *
PyEval_GetLocals(void)
{
    // We need to return a borrowed reference here, so some tricks are needed
    PyThreadState *tstate = _PyThreadState_GET();
     _PyInterpreterFrame *current_frame = _PyThreadState_GetFrame(tstate);
    if (current_frame == NULL) {
        _PyErr_SetString(tstate, PyExc_SystemError, "frame does not exist");
        return NULL;
    }

    // Be aware that this returns a new reference
    PyObject *locals = _PyFrame_GetLocals(current_frame);

    if (locals == NULL) {
        return NULL;
    }

    if (PyFrameLocalsProxy_Check(locals)) {
        PyFrameObject *f = _PyFrame_GetFrameObject(current_frame);
        if (f == NULL) {
            Py_DECREF(locals);
            return NULL;
        }

        PyObject *ret = f->f_locals_cache;
        if (ret == NULL) {
            ret = PyDict_New();
            if (ret == NULL) {
                Py_DECREF(locals);
                return NULL;
            }
            f->f_locals_cache = ret;
        }
        if (PyDict_Update(ret, locals) < 0) {
            // At this point, if the cache dict is broken, it will stay broken, as
            // trying to clean it up or replace it will just cause other problems
            ret = NULL;
        }
        Py_DECREF(locals);
        return ret;
    }

    assert(PyMapping_Check(locals));
    assert(Py_REFCNT(locals) > 1);
    Py_DECREF(locals);

    return locals;
}

PyObject *
_PyEval_GetFrameLocals(void)
{
    PyThreadState *tstate = _PyThreadState_GET();
     _PyInterpreterFrame *current_frame = _PyThreadState_GetFrame(tstate);
    if (current_frame == NULL) {
        _PyErr_SetString(tstate, PyExc_SystemError, "frame does not exist");
        return NULL;
    }

    PyObject *locals = _PyFrame_GetLocals(current_frame);
    if (locals == NULL) {
        return NULL;
    }

    if (PyFrameLocalsProxy_Check(locals)) {
        PyObject* ret = PyDict_New();
        if (ret == NULL) {
            Py_DECREF(locals);
            return NULL;
        }
        if (PyDict_Update(ret, locals) < 0) {
            Py_DECREF(ret);
            Py_DECREF(locals);
            return NULL;
        }
        Py_DECREF(locals);
        return ret;
    }

    assert(PyMapping_Check(locals));
    return locals;
}

static PyObject *
_PyEval_GetGlobals(PyThreadState *tstate)
{
    _PyInterpreterFrame *current_frame = _PyThreadState_GetFrame(tstate);
    if (current_frame == NULL) {
        return NULL;
    }
    return current_frame->f_globals;
}

PyObject *
PyEval_GetGlobals(void)
{
    PyThreadState *tstate = _PyThreadState_GET();
    return _PyEval_GetGlobals(tstate);
}

PyObject *
_PyEval_GetGlobalsFromRunningMain(PyThreadState *tstate)
{
    if (!_PyInterpreterState_IsRunningMain(tstate->interp)) {
        return NULL;
    }
    PyObject *mod = _Py_GetMainModule(tstate);
    if (_Py_CheckMainModule(mod) < 0) {
        Py_XDECREF(mod);
        return NULL;
    }
    PyObject *globals = PyModule_GetDict(mod);  // borrowed
    Py_DECREF(mod);
    return globals;
}

static PyObject *
get_globals_builtins(PyObject *globals)
{
    PyObject *builtins = NULL;
    if (PyAnyDict_Check(globals)) {
        if (PyDict_GetItemRef(globals, &_Py_ID(__builtins__), &builtins) < 0) {
            return NULL;
        }
    }
    else {
        if (PyMapping_GetOptionalItem(
                        globals, &_Py_ID(__builtins__), &builtins) < 0)
        {
            return NULL;
        }
    }
    return builtins;
}

static int
set_globals_builtins(PyObject *globals, PyObject *builtins)
{
    if (PyDict_Check(globals)) {
        if (PyDict_SetItem(globals, &_Py_ID(__builtins__), builtins) < 0) {
            return -1;
        }
    }
    else {
        if (PyObject_SetItem(globals, &_Py_ID(__builtins__), builtins) < 0) {
            if (PyFrozenDict_Check(globals)) {
                PyErr_SetString(PyExc_TypeError,
                                "cannot assign __builtins__ to frozendict globals");
            }
            return -1;
        }
    }
    return 0;
}

int
_PyEval_EnsureBuiltins(PyThreadState *tstate, PyObject *globals,
                       PyObject **p_builtins)
{
    PyObject *builtins = get_globals_builtins(globals);
    if (builtins == NULL) {
        if (_PyErr_Occurred(tstate)) {
            return -1;
        }
        builtins = PyEval_GetBuiltins();  // borrowed
        if (builtins == NULL) {
            assert(_PyErr_Occurred(tstate));
            return -1;
        }
        Py_INCREF(builtins);
        if (set_globals_builtins(globals, builtins) < 0) {
            Py_DECREF(builtins);
            return -1;
        }
    }
    if (p_builtins != NULL) {
        *p_builtins = builtins;
    }
    else {
        Py_DECREF(builtins);
    }
    return 0;
}

int
_PyEval_EnsureBuiltinsWithModule(PyThreadState *tstate, PyObject *globals,
                                 PyObject **p_builtins)
{
    PyObject *builtins = get_globals_builtins(globals);
    if (builtins == NULL) {
        if (_PyErr_Occurred(tstate)) {
            return -1;
        }
        builtins = PyImport_ImportModuleLevel("builtins", NULL, NULL, NULL, 0);
        if (builtins == NULL) {
            return -1;
        }
        if (set_globals_builtins(globals, builtins) < 0) {
            Py_DECREF(builtins);
            return -1;
        }
    }
    if (p_builtins != NULL) {
        *p_builtins = builtins;
    }
    else {
        Py_DECREF(builtins);
    }
    return 0;
}

PyObject*
PyEval_GetFrameLocals(void)
{
    return _PyEval_GetFrameLocals();
}

PyObject* PyEval_GetFrameGlobals(void)
{
    PyThreadState *tstate = _PyThreadState_GET();
    _PyInterpreterFrame *current_frame = _PyThreadState_GetFrame(tstate);
    if (current_frame == NULL) {
        return NULL;
    }
    return Py_XNewRef(current_frame->f_globals);
}

PyObject* PyEval_GetFrameBuiltins(void)
{
    PyThreadState *tstate = _PyThreadState_GET();
    return Py_XNewRef(_PyEval_GetBuiltins(tstate));
}

int
PyEval_MergeCompilerFlags(PyCompilerFlags *cf)
{
    PyThreadState *tstate = _PyThreadState_GET();
    _PyInterpreterFrame *current_frame = tstate->current_frame;
    if (current_frame == tstate->base_frame) {
        current_frame = NULL;
    }
    int result = cf->cf_flags != 0;

    if (current_frame != NULL) {
        const int codeflags = _PyFrame_GetCode(current_frame)->co_flags;
        const int compilerflags = codeflags & PyCF_MASK;
        if (compilerflags) {
            result = 1;
            cf->cf_flags |= compilerflags;
        }
    }
    return result;
}

static const char *
functionobject_get_name(PyFunctionObject *f)
{
#ifdef Py_GIL_DISABLED
    for (;;) {
        PyObject *name = Py_NewRef(FT_ATOMIC_LOAD_PTR_ACQUIRE(f->func_name));
        // UTF-8 conversion may detach while acquiring the string's lock.
        // This could result in func_name being freed if func_name was
        // recently replaced using _PyObject_XSetRefDelayed().  The returned
        // char* is only valid until the next quiescent point.
        const char *result = PyUnicode_AsUTF8(name);
        if (result == NULL) {
            Py_DECREF(name);
            return NULL;
        }
        int unchanged = name == FT_ATOMIC_LOAD_PTR_ACQUIRE(f->func_name);
        Py_DECREF(name);
        if (unchanged) {
            return result;
        }
    }
#else
    return PyUnicode_AsUTF8(f->func_name);
#endif
}

const char *
PyEval_GetFuncName(PyObject *func)
{
    if (PyMethod_Check(func))
        return PyEval_GetFuncName(PyMethod_GET_FUNCTION(func));
    else if (PyFunction_Check(func)) {
        return functionobject_get_name((PyFunctionObject *)func);
    }
    else if (PyCFunction_Check(func))
        return ((PyCFunctionObject*)func)->m_ml->ml_name;
    else
        return Py_TYPE(func)->tp_name;
}

const char *
PyEval_GetFuncDesc(PyObject *func)
{
    if (PyMethod_Check(func))
        return "()";
    else if (PyFunction_Check(func))
        return "()";
    else if (PyCFunction_Check(func))
        return "()";
    else
        return " object";
}

/* Extract a slice index from a PyLong or an object with the
   nb_index slot defined, and store in *pi.
   Silently reduce values larger than PY_SSIZE_T_MAX to PY_SSIZE_T_MAX,
   and silently boost values less than PY_SSIZE_T_MIN to PY_SSIZE_T_MIN.
   Return 0 on error, 1 on success.
*/
int
_PyEval_SliceIndex(PyObject *v, Py_ssize_t *pi)
{
    if (Py_IsNone(v)) {
        return 1;
    }
    return _PyEval_SliceIndexNotNone(v, pi);
}

int
_PyEval_SliceIndexNotNone(PyObject *v, Py_ssize_t *pi)
{
    PyThreadState *tstate = _PyThreadState_GET();
    Py_ssize_t x;
    if (PyLong_CheckExact(v) && _PyLong_IsCompact((PyLongObject *)v)) {
        *pi = _PyLong_CompactValue((PyLongObject *)v);
        return 1;
    }
    if (_PyIndex_Check(v)) {
        x = PyNumber_AsSsize_t(v, NULL);
        if (x == -1 && _PyErr_Occurred(tstate))
            return 0;
    }
    else {
        _PyErr_SetString(tstate, PyExc_TypeError,
                         "slice indices must be integers or "
                         "have an __index__ method");
        return 0;
    }
    *pi = x;
    return 1;
}

int
_PyEval_UnpackIndices(PyObject *start, PyObject *stop,
                      Py_ssize_t len,
                      Py_ssize_t *istart, Py_ssize_t *istop)
{
    if (len < 0) {
        return 0;
    }
    *istart = 0;
    *istop = PY_SSIZE_T_MAX;
    if (!_PyEval_SliceIndex(start, istart)) {
        return 0;
    }
    if (!_PyEval_SliceIndex(stop, istop)) {
        return 0;
    }
    PySlice_AdjustIndices(len, istart, istop, 1);
    return 1;
}

PyObject *
_PyEval_ImportName(PyThreadState *tstate, PyObject *builtins,
            PyObject *globals, PyObject *locals, PyObject *name,
            PyObject *fromlist, PyObject *level)
{
    PyObject *import_func;
    if (PyMapping_GetOptionalItem(builtins, &_Py_ID(__import__),
                                  &import_func) < 0) {
        return NULL;
    }
    if (import_func == NULL) {
        _PyErr_SetString(tstate, PyExc_ImportError, "__import__ not found");
        return NULL;
    }

    PyObject *res = _PyEval_ImportNameWithImport(
        tstate, import_func, globals, locals, name, fromlist, level);
    Py_DECREF(import_func);
    return res;
}

PyObject *
_PyEval_ImportNameWithImport(PyThreadState *tstate, PyObject *import_func,
                             PyObject *globals, PyObject *locals,
                             PyObject *name, PyObject *fromlist, PyObject *level)
{
    if (locals == NULL) {
        locals = Py_None;
    }

    /* Fast path for not overloaded __import__. */
    if (_PyImport_IsDefaultImportFunc(tstate->interp, import_func)) {
        int ilevel = PyLong_AsInt(level);
        if (ilevel == -1 && _PyErr_Occurred(tstate)) {
            return NULL;
        }
        return PyImport_ImportModuleLevelObject(
                        name,
                        globals,
                        locals,
                        fromlist,
                        ilevel);
    }

    PyObject *args[5] = {name, globals, locals, fromlist, level};
    PyObject *res = PyObject_Vectorcall(import_func, args, 5, NULL);
    return res;
}

static int
check_lazy_import_compatibility(PyThreadState *tstate, PyObject *globals,
                               PyObject *name, PyObject *level)
{
     // Check if this module should be imported lazily due to
     // the compatibility mode support via __lazy_modules__.
    PyObject *lazy_modules = NULL;
    PyObject *abs_name = NULL;
    int res = -1;

    if (globals != NULL &&
        PyMapping_GetOptionalItem(globals, &_Py_ID(__lazy_modules__),
                                  &lazy_modules) < 0)
    {
        return -1;
    }
    if (lazy_modules == NULL) {
        assert(!PyErr_Occurred());
        return 0;
    }

    int ilevel = PyLong_AsInt(level);
    if (ilevel == -1 && _PyErr_Occurred(tstate)) {
        goto error;
    }

    abs_name = _PyImport_GetAbsName(tstate, name, globals, ilevel);
    if (abs_name == NULL) {
        goto error;
    }

    res = PySequence_Contains(lazy_modules, abs_name);
error:
    Py_XDECREF(abs_name);
    Py_XDECREF(lazy_modules);
    return res;
}

static int
is_lazy_import_module_level(void)
{
    _PyInterpreterFrame *frame = _PyEval_GetFrame();
    return frame != NULL && frame->f_globals == frame->f_locals;
}

PyObject *
_PyEval_LazyImportName(PyThreadState *tstate, PyObject *builtins,
                       PyObject *globals, PyObject *locals, PyObject *name,
                       PyObject *fromlist, PyObject *level, int lazy)
{
    PyObject *res = NULL;
    // Check if global policy overrides the local syntax
    switch (PyImport_GetLazyImportsMode()) {
        case PyImport_LAZY_ALL:
            if (!lazy) {
                lazy = is_lazy_import_module_level();
            }
            break;
        case PyImport_LAZY_NORMAL:
            break;
    }

    if (!lazy) {
        // See if __lazy_modules__ forces this to be lazy.
        // __lazy_modules__ only applies at module level; exec() inside
        // functions or classes should remain eager.
        if (is_lazy_import_module_level()) {
            lazy = check_lazy_import_compatibility(tstate, globals, name, level);
            if (lazy < 0) {
                return NULL;
            }
        }
    }

    if (!lazy) {
        // Not a lazy import or lazy imports are disabled, fallback to the
        // regular import.
        return _PyEval_ImportName(tstate, builtins, globals, locals,
                                  name, fromlist, level);
    }

    PyObject *lazy_import_func;
    if (PyMapping_GetOptionalItem(builtins, &_Py_ID(__lazy_import__),
                                  &lazy_import_func) < 0) {
        goto error;
    }
    if (lazy_import_func == NULL) {
        assert(!PyErr_Occurred());
        _PyErr_SetString(tstate, PyExc_ImportError,
                         "__lazy_import__ not found");
        goto error;
    }

    if (locals == NULL) {
        locals = Py_None;
    }

    if (_PyImport_IsDefaultLazyImportFunc(tstate->interp, lazy_import_func)) {
        int ilevel = PyLong_AsInt(level);
        if (ilevel == -1 && PyErr_Occurred()) {
            goto error;
        }

        res = _PyImport_LazyImportModuleLevelObject(
            tstate, name, builtins, globals, locals, fromlist, ilevel
        );
        goto error;
    }

    PyObject *args[5] = {name, globals, locals, fromlist, level};
    res = PyObject_Vectorcall(lazy_import_func, args, 5, NULL);
error:
    Py_XDECREF(lazy_import_func);
    return res;
}

PyObject *
_PyEval_ImportFrom(PyThreadState *tstate, PyObject *v, PyObject *name)
{
    PyObject *x;
    PyObject *fullmodname, *mod_name, *origin, *mod_name_or_unknown, *errmsg, *spec;

    if (PyObject_GetOptionalAttr(v, name, &x) != 0) {
        return x;
    }
    /* Issue #17636: in case this failed because of a circular relative
       import, try to fallback on reading the module directly from
       sys.modules. */
    if (PyObject_GetOptionalAttr(v, &_Py_ID(__name__), &mod_name) < 0) {
        return NULL;
    }
    if (mod_name == NULL || !PyUnicode_Check(mod_name)) {
        Py_CLEAR(mod_name);
        goto error;
    }
    fullmodname = PyUnicode_FromFormat("%U.%U", mod_name, name);
    if (fullmodname == NULL) {
        Py_DECREF(mod_name);
        return NULL;
    }
    x = PyImport_GetModule(fullmodname);
    Py_DECREF(fullmodname);
    if (x == NULL && !_PyErr_Occurred(tstate)) {
        goto error;
    }
    Py_DECREF(mod_name);
    return x;

 error:
    if (mod_name == NULL) {
        mod_name_or_unknown = PyUnicode_FromString("<unknown module name>");
        if (mod_name_or_unknown == NULL) {
            return NULL;
        }
    } else {
        mod_name_or_unknown = mod_name;
    }
    // mod_name is no longer an owned reference
    assert(mod_name_or_unknown);
    assert(mod_name == NULL || mod_name == mod_name_or_unknown);

    origin = NULL;
    if (PyObject_GetOptionalAttr(v, &_Py_ID(__spec__), &spec) < 0) {
        Py_DECREF(mod_name_or_unknown);
        return NULL;
    }
    if (spec == NULL) {
        errmsg = PyUnicode_FromFormat(
            "cannot import name %R from %R (unknown location)",
            name, mod_name_or_unknown
        );
        goto done_with_errmsg;
    }
    if (_PyModuleSpec_GetFileOrigin(spec, &origin) < 0) {
        goto done;
    }

    int is_possibly_shadowing = _PyModule_IsPossiblyShadowing(origin);
    if (is_possibly_shadowing < 0) {
        goto done;
    }
    int is_possibly_shadowing_stdlib = 0;
    if (is_possibly_shadowing) {
        PyObject *stdlib_modules;
        if (PySys_GetOptionalAttrString("stdlib_module_names", &stdlib_modules) < 0) {
            goto done;
        }
        if (stdlib_modules && PyAnySet_Check(stdlib_modules)) {
            is_possibly_shadowing_stdlib = PySet_Contains(stdlib_modules, mod_name_or_unknown);
            if (is_possibly_shadowing_stdlib < 0) {
                Py_DECREF(stdlib_modules);
                goto done;
            }
        }
        Py_XDECREF(stdlib_modules);
    }

    if (origin == NULL && PyModule_Check(v)) {
        // Fall back to __file__ for diagnostics if we don't have
        // an origin that is a location
        origin = PyModule_GetFilenameObject(v);
        if (origin == NULL) {
            if (!PyErr_ExceptionMatches(PyExc_SystemError)) {
                goto done;
            }
            // PyModule_GetFilenameObject raised "module filename missing"
            _PyErr_Clear(tstate);
        }
        assert(origin == NULL || PyUnicode_Check(origin));
    }

    if (is_possibly_shadowing_stdlib) {
        assert(origin);
        errmsg = PyUnicode_FromFormat(
            "cannot import name %R from %R "
            "(consider renaming %R since it has the same "
            "name as the standard library module named %R "
            "and prevents importing that standard library module)",
            name, mod_name_or_unknown, origin, mod_name_or_unknown
        );
    }
    else {
        int rc = _PyModuleSpec_IsInitializing(spec);
        if (rc < 0) {
            goto done;
        }
        else if (rc > 0) {
            if (is_possibly_shadowing) {
                assert(origin);
                // For non-stdlib modules, only mention the possibility of
                // shadowing if the module is being initialized.
                errmsg = PyUnicode_FromFormat(
                    "cannot import name %R from %R "
                    "(consider renaming %R if it has the same name "
                    "as a library you intended to import)",
                    name, mod_name_or_unknown, origin
                );
            }
            else if (origin) {
                errmsg = PyUnicode_FromFormat(
                    "cannot import name %R from partially initialized module %R "
                    "(most likely due to a circular import) (%S)",
                    name, mod_name_or_unknown, origin
                );
            }
            else {
                errmsg = PyUnicode_FromFormat(
                    "cannot import name %R from partially initialized module %R "
                    "(most likely due to a circular import)",
                    name, mod_name_or_unknown
                );
            }
        }
        else {
            assert(rc == 0);
            if (origin) {
                errmsg = PyUnicode_FromFormat(
                    "cannot import name %R from %R (%S)",
                    name, mod_name_or_unknown, origin
                );
            }
            else {
                errmsg = PyUnicode_FromFormat(
                    "cannot import name %R from %R (unknown location)",
                    name, mod_name_or_unknown
                );
            }
        }
    }

done_with_errmsg:
    if (errmsg != NULL) {
        /* NULL checks for mod_name and origin done by _PyErr_SetImportErrorWithNameFrom */
        _PyErr_SetImportErrorWithNameFrom(errmsg, mod_name, origin, name);
        Py_DECREF(errmsg);
    }

done:
    Py_XDECREF(origin);
    Py_XDECREF(spec);
    Py_DECREF(mod_name_or_unknown);
    return NULL;
}

#define CANNOT_CATCH_MSG "catching classes that do not inherit from "\
                         "BaseException is not allowed"

#define CANNOT_EXCEPT_STAR_EG "catching ExceptionGroup with except* "\
                              "is not allowed. Use except instead."

int
_PyEval_CheckExceptTypeValid(PyThreadState *tstate, PyObject* right)
{
    if (PyTuple_Check(right)) {
        Py_ssize_t i, length;
        length = PyTuple_GET_SIZE(right);
        for (i = 0; i < length; i++) {
            PyObject *exc = PyTuple_GET_ITEM(right, i);
            if (!PyExceptionClass_Check(exc)) {
                _PyErr_SetString(tstate, PyExc_TypeError,
                    CANNOT_CATCH_MSG);
                return -1;
            }
        }
    }
    else {
        if (!PyExceptionClass_Check(right)) {
            _PyErr_SetString(tstate, PyExc_TypeError,
                CANNOT_CATCH_MSG);
            return -1;
        }
    }
    return 0;
}

int
_PyEval_CheckExceptStarTypeValid(PyThreadState *tstate, PyObject* right)
{
    if (_PyEval_CheckExceptTypeValid(tstate, right) < 0) {
        return -1;
    }

    /* reject except *ExceptionGroup */

    int is_subclass = 0;
    if (PyTuple_Check(right)) {
        Py_ssize_t length = PyTuple_GET_SIZE(right);
        for (Py_ssize_t i = 0; i < length; i++) {
            PyObject *exc = PyTuple_GET_ITEM(right, i);
            is_subclass = PyObject_IsSubclass(exc, PyExc_BaseExceptionGroup);
            if (is_subclass < 0) {
                return -1;
            }
            if (is_subclass) {
                break;
            }
        }
    }
    else {
        is_subclass = PyObject_IsSubclass(right, PyExc_BaseExceptionGroup);
        if (is_subclass < 0) {
            return -1;
        }
    }
    if (is_subclass) {
        _PyErr_SetString(tstate, PyExc_TypeError,
            CANNOT_EXCEPT_STAR_EG);
            return -1;
    }
    return 0;
}

int
_Py_Check_ArgsIterable(PyThreadState *tstate, PyObject *func, PyObject *args)
{
    if (Py_TYPE(args)->tp_iter == NULL && !PySequence_Check(args)) {
        _PyErr_Format(tstate, PyExc_TypeError,
                      "Value after * must be an iterable, not %.200s",
                      Py_TYPE(args)->tp_name);
        return -1;
    }
    return 0;
}

void
_PyEval_FormatKwargsError(PyThreadState *tstate, PyObject *func, PyObject *kwargs, PyObject *dupkey)
{
    if (dupkey != NULL) {
        PyObject *funcstr = _PyObject_FunctionStr(func);
        _PyErr_Format(
            tstate, PyExc_TypeError,
            "%V got multiple values for keyword argument '%S'",
            funcstr, "function", dupkey);
        Py_XDECREF(funcstr);
        return;
    }
    /* _PyDict_MergeUniq raises attribute
     * error (percolated from an attempt
     * to get 'keys' attribute) instead of
     * a type error if its second argument
     * is not a mapping.
     */
    if (_PyErr_ExceptionMatches(tstate, PyExc_AttributeError)) {
        PyObject *exc = _PyErr_GetRaisedException(tstate);
        int has_keys = PyObject_HasAttrWithError(kwargs, &_Py_ID(keys));
        if (has_keys == 0) {
            _PyErr_Format(
                tstate, PyExc_TypeError,
                "Value after ** must be a mapping, not %T",
                kwargs);
            Py_DECREF(exc);
        }
        else {
            _PyErr_ChainExceptions1Tstate(tstate, exc);
        }
    }
}

void
_PyEval_FormatExcCheckArg(PyThreadState *tstate, PyObject *exc,
                          const char *format_str, PyObject *obj)
{
    const char *obj_str;

    if (!obj)
        return;

    obj_str = PyUnicode_AsUTF8(obj);
    if (!obj_str)
        return;

    _PyErr_Format(tstate, exc, format_str, obj_str);

    if (exc == PyExc_NameError) {
        // Include the name in the NameError exceptions to offer suggestions later.
        PyObject *exc = PyErr_GetRaisedException();
        if (PyErr_GivenExceptionMatches(exc, PyExc_NameError)) {
            if (((PyNameErrorObject*)exc)->name == NULL) {
                // We do not care if this fails because we are going to restore the
                // NameError anyway.
                (void)PyObject_SetAttr(exc, &_Py_ID(name), obj);
            }
        }
        PyErr_SetRaisedException(exc);
    }
}

void
_PyEval_FormatExcUnbound(PyThreadState *tstate, PyCodeObject *co, int oparg)
{
    PyObject *name;
    /* Don't stomp existing exception */
    if (_PyErr_Occurred(tstate))
        return;
    name = PyTuple_GET_ITEM(co->co_localsplusnames, oparg);
    if (oparg < PyUnstable_Code_GetFirstFree(co)) {
        _PyEval_FormatExcCheckArg(tstate, PyExc_UnboundLocalError,
                                  UNBOUNDLOCAL_ERROR_MSG, name);
    } else {
        _PyEval_FormatExcCheckArg(tstate, PyExc_NameError,
                                  UNBOUNDFREE_ERROR_MSG, name);
    }
}

void
_PyEval_FormatAwaitableError(PyThreadState *tstate, PyTypeObject *type, int oparg)
{
    if (type->tp_as_async == NULL || type->tp_as_async->am_await == NULL) {
        if (oparg == 1) {
            _PyErr_Format(tstate, PyExc_TypeError,
                          "'async with' received an object from __aenter__ "
                          "that does not implement __await__: %.100s",
                          type->tp_name);
        }
        else if (oparg == 2) {
            _PyErr_Format(tstate, PyExc_TypeError,
                          "'async with' received an object from __aexit__ "
                          "that does not implement __await__: %.100s",
                          type->tp_name);
        }
    }
}


Py_ssize_t
PyUnstable_Eval_RequestCodeExtraIndex(freefunc free)
{
    PyInterpreterState *interp = _PyInterpreterState_GET();
    Py_ssize_t new_index;

#ifdef Py_GIL_DISABLED
    struct _py_code_state *state = &interp->code_state;
    FT_MUTEX_LOCK(&state->mutex);
#endif

    if (interp->co_extra_user_count >= MAX_CO_EXTRA_USERS - 1) {
#ifdef Py_GIL_DISABLED
        FT_MUTEX_UNLOCK(&state->mutex);
#endif
        return -1;
    }

    new_index = interp->co_extra_user_count;
    interp->co_extra_freefuncs[new_index] = free;

    // Publish freefuncs[new_index] before making the index visible.
    FT_ATOMIC_STORE_SSIZE_RELEASE(interp->co_extra_user_count, new_index + 1);

#ifdef Py_GIL_DISABLED
    FT_MUTEX_UNLOCK(&state->mutex);
#endif
    return new_index;
}

/* Implement Py_EnterRecursiveCall() and Py_LeaveRecursiveCall() as functions
   for the limited API. */

int Py_EnterRecursiveCall(const char *where)
{
    return _Py_EnterRecursiveCall(where);
}

void Py_LeaveRecursiveCall(void)
{
    _Py_LeaveRecursiveCall();
}

PyObject *
_PyEval_GetANext(PyObject *aiter)
{
    unaryfunc getter = NULL;
    PyObject *next_iter = NULL;
    PyTypeObject *type = Py_TYPE(aiter);
    if (PyAsyncGen_CheckExact(aiter)) {
        return type->tp_as_async->am_anext(aiter);
    }
    if (type->tp_as_async != NULL){
        getter = type->tp_as_async->am_anext;
    }

    if (getter != NULL) {
        next_iter = (*getter)(aiter);
        if (next_iter == NULL) {
            return NULL;
        }
    }
    else {
        PyErr_Format(PyExc_TypeError,
                        "'async for' requires an iterator with "
                        "__anext__ method, got %.100s",
                        type->tp_name);
        return NULL;
    }

    PyObject *awaitable = _PyCoro_GetAwaitableIter(next_iter);
    if (awaitable == NULL) {
        _PyErr_FormatFromCause(
            PyExc_TypeError,
            "'async for' received an invalid object "
            "from __anext__: %.100s",
            Py_TYPE(next_iter)->tp_name);
    }
    Py_DECREF(next_iter);
    return awaitable;
}

void
_PyEval_LoadGlobalStackRef(PyObject *globals, PyObject *builtins, PyObject *name, _PyStackRef *writeto)
{
    PyObject *namespace = globals;
    if (PyAnyDict_CheckExact(globals) && PyAnyDict_CheckExact(builtins)) {
        namespace = _PyDict_LoadGlobalStackRef((PyDictObject *)globals,
                                             (PyDictObject *)builtins,
                                             name, writeto);
        if (PyStackRef_IsNull(*writeto) && !PyErr_Occurred()) {
            // A missing key does not set an exception in the dictionary helper.
            _PyEval_FormatExcCheckArg(PyThreadState_GET(), PyExc_NameError,
                                        NAME_ERROR_MSG, name);
        }
    }
    else {
        /* Slow-path if globals or builtins is not a dict */
        /* namespace 1: globals */
        PyObject *res;
        if (PyMapping_GetOptionalItem(globals, name, &res) < 0) {
            *writeto = PyStackRef_NULL;
            return;
        }
        if (res == NULL) {
            /* namespace 2: builtins */
            namespace = builtins;
            if (PyMapping_GetOptionalItem(builtins, name, &res) < 0) {
                *writeto = PyStackRef_NULL;
                return;
            }
            if (res == NULL) {
                _PyEval_FormatExcCheckArg(
                            PyThreadState_GET(), PyExc_NameError,
                            NAME_ERROR_MSG, name);
                *writeto = PyStackRef_NULL;
                return;
            }
        }
        *writeto = PyStackRef_FromPyObjectSteal(res);
    }

    PyObject *res_o = PyStackRef_AsPyObjectBorrow(*writeto);
    if (res_o != NULL && PyLazyImport_CheckExact(res_o)) {
        PyObject *l_v = _PyLazyImport_Reify(
            PyThreadState_GET(), res_o, name, namespace);
        PyStackRef_CLOSE(writeto[0]);
        *writeto = l_v == NULL ? PyStackRef_NULL : PyStackRef_FromPyObjectSteal(l_v);
    }
}

PyObject *
_PyEval_GetAwaitable(PyObject *iterable, int oparg)
{
    PyObject *iter = _PyCoro_GetAwaitableIter(iterable);

    if (iter == NULL) {
        _PyEval_FormatAwaitableError(PyThreadState_GET(),
            Py_TYPE(iterable), oparg);
    }
    else if (PyCoro_CheckExact(iter)) {
        PyCoroObject *coro = (PyCoroObject *)iter;
        int8_t frame_state = FT_ATOMIC_LOAD_INT8_RELAXED(coro->cr_frame_state);
        if (frame_state == FRAME_SUSPENDED_YIELD_FROM ||
            frame_state == FRAME_SUSPENDED_YIELD_FROM_LOCKED)
        {
            /* `iter` is a coroutine object that is being awaited. */
            Py_CLEAR(iter);
            _PyErr_SetString(PyThreadState_GET(), PyExc_RuntimeError,
                             "coroutine is being awaited already");
        }
    }
    return iter;
}

PyObject *
_PyEval_LoadName(PyThreadState *tstate, _PyInterpreterFrame *frame, PyObject *name)
{
    PyObject *value;
    PyObject *namespace = frame->f_locals;
    if (namespace == NULL) {
        _PyErr_SetString(tstate, PyExc_SystemError,
                            "no locals found");
        return NULL;
    }
    if (PyMapping_GetOptionalItem(namespace, name, &value) < 0) {
        return NULL;
    }
    if (value != NULL) {
        goto found;
    }
    namespace = frame->f_globals;
    if (PyDict_GetItemRef(namespace, name, &value) < 0) {
        return NULL;
    }
    if (value != NULL) {
        goto found;
    }
    namespace = frame->f_builtins;
    if (PyMapping_GetOptionalItem(namespace, name, &value) < 0) {
        return NULL;
    }
    if (value == NULL) {
        _PyEval_FormatExcCheckArg(
                    tstate, PyExc_NameError,
                            NAME_ERROR_MSG, name);
        return NULL;
    }
found:
    if (PyLazyImport_CheckExact(value)) {
        Py_SETREF(value, _PyLazyImport_Reify(tstate, value, name, namespace));
    }
    return value;
}

_PyStackRef _PyForIter_VirtualIteratorNext(PyThreadState* tstate, _PyInterpreterFrame* frame, _PyStackRef iter, _PyStackRef* index_ptr)
{
    PyObject *iter_o = PyStackRef_AsPyObjectBorrow(iter);
    _PyStackRef index = *index_ptr;
    if (PyStackRef_IsTaggedInt(index)) {
        intptr_t i = PyStackRef_UntagInt(index);
        assert(i >= 0);
        if (PyDict_CheckExact(iter_o)) {
            Py_ssize_t pos = (Py_ssize_t)i;
            PyObject *key, *val;
            if (!_PyDict_Next(iter_o, &pos, &key, &val, NULL)) {
                return PyStackRef_NULL;
            }
            *index_ptr = PyStackRef_TagInt(pos);
            return PyStackRef_FromPyObjectNew(key);
        }
        _PyObjectIndexPair next_index = Py_TYPE(iter_o)->_tp_iteritem(iter_o, i);
        i = next_index.index;
        PyObject *next = next_index.object;
        if (next == NULL) {
            return i < 0 ? PyStackRef_ERROR : PyStackRef_NULL;
        }
        *index_ptr = PyStackRef_TagInt(i);
        return PyStackRef_FromPyObjectSteal(next);
    }
    PyObject *next = (*Py_TYPE(iter_o)->tp_iternext)(iter_o);
    if (next == NULL) {
        if (_PyErr_Occurred(tstate)) {
            if (_PyErr_ExceptionMatches(tstate, PyExc_StopIteration)) {
                _PyEval_MonitorRaise(tstate, frame, frame->instr_ptr);
                _PyErr_Clear(tstate);
            }
            else {
                return PyStackRef_ERROR;
            }
        }
        return PyStackRef_NULL;
    }
    return PyStackRef_FromPyObjectSteal(next);
}

/* Check if a 'cls' provides the given special method. */
static inline int
type_has_special_method(PyTypeObject *cls, PyObject *name)
{
    // _PyType_Lookup() does not set an exception and returns a borrowed ref
    assert(!PyErr_Occurred());
    PyObject *r = _PyType_Lookup(cls, name);
    return r != NULL && Py_TYPE(r)->tp_descr_get != NULL;
}

int
_PyEval_SpecialMethodCanSuggest(PyObject *self, int oparg)
{
    PyTypeObject *type = Py_TYPE(self);
    switch (oparg) {
        case SPECIAL___ENTER__:
        case SPECIAL___EXIT__: {
            return type_has_special_method(type, &_Py_ID(__aenter__))
                   && type_has_special_method(type, &_Py_ID(__aexit__));
        }
        case SPECIAL___AENTER__:
        case SPECIAL___AEXIT__: {
            return type_has_special_method(type, &_Py_ID(__enter__))
                   && type_has_special_method(type, &_Py_ID(__exit__));
        }
        default:
            Py_FatalError("unsupported special method");
    }
}

static inline Py_ALWAYS_INLINE PyLongObject *
_PyLong_EnsureMutable2Digit_Local(_PyInterpreterFrame *frame, int v_idx, stwodigits *out)
{
    _PyStackRef ref = frame->localsplus[v_idx];
    if (__builtin_expect(PyStackRef_IsNull(ref) || PyStackRef_IsTaggedInt(ref), 0)) {
        return NULL;
    }
    PyObject *o = PyStackRef_AsPyObjectBorrow(ref);
    if (__builtin_expect(!PyLong_CheckExact(o), 0)) {
        return NULL;
    }
    PyLongObject *lo = (PyLongObject *)o;
    if (__builtin_expect(lo->long_value.lv_tag >= (3 << _PyLong_NON_SIZE_BITS), 0)) {
        return NULL;
    }
    *out = _PyLong_AsSTwoDigits_Fast(lo);
    if (PyStackRef_RefcountOnObject(ref) && _PyObject_IsUniquelyReferenced(o) &&
        _PyLong_DigitCount(lo) <= 2)
    {
        return lo;
    }
    PyLongObject *v = _Py_FREELIST_POP(PyLongObject, ints);
    if (v == NULL) {
        _Py_COMP_DIAG_PUSH
        _Py_COMP_DIAG_IGNORE_DEPR_DECLS
        v = _PyLong_New(2);
        _Py_COMP_DIAG_POP
        if (__builtin_expect(v == NULL, 0)) {
            PyErr_Clear();
            return NULL;
        }
    }
    stwodigits x = *out;
    twodigits abs_x = x < 0 ? 0U - (twodigits)x : (twodigits)x;
    int sign = x == 0 ? 0 : (x < 0 ? -1 : 1);
    Py_ssize_t ndigits = x == 0 ? 0 : ((abs_x >> PyLong_SHIFT) == 0 ? 1 : 2);
    _PyLong_SetSignAndDigitCount(v, sign, ndigits);
    v->long_value.ob_digit[0] = (digit)(abs_x & PyLong_MASK);
    if (ndigits == 2) {
        v->long_value.ob_digit[1] = (digit)(abs_x >> PyLong_SHIFT);
    }
    frame->localsplus[v_idx] = PyStackRef_FromPyObjectStealMortal((PyObject *)v);
    if (PyStackRef_RefcountOnObject(ref)) {
        PyStackRef_CLOSE_SPECIALIZED(ref, _PyLong_ExactDealloc);
    }
    return v;
}

static inline Py_ALWAYS_INLINE void
_PyLong_WriteMutable2Digit(PyLongObject *lo, _PyInterpreterFrame *frame, int v_idx, stwodigits x)
{
    if (__builtin_expect(_PY_IS_SMALL_INT(x), 0)) {
        _PyStackRef old_ref = frame->localsplus[v_idx];
        frame->localsplus[v_idx] = PyStackRef_FromPyObjectBorrow(
            (PyObject *)&_PyLong_SMALL_INTS[_PY_NSMALLNEGINTS + x]);
        if (PyStackRef_RefcountOnObject(old_ref)) {
            PyStackRef_CLOSE_SPECIALIZED(old_ref, _PyLong_ExactDealloc);
        }
        return;
    }
    twodigits abs_x = x < 0 ? 0U - (twodigits)x : (twodigits)x;
    if (__builtin_expect((abs_x >> (2 * PyLong_SHIFT)) != 0, 0)) {
        PyObject *big = PyLong_FromLongLong(x);
        if (big != NULL) {
            _PyStackRef old_ref = frame->localsplus[v_idx];
            frame->localsplus[v_idx] = PyStackRef_FromPyObjectSteal(big);
            if (PyStackRef_RefcountOnObject(old_ref)) {
                PyStackRef_CLOSE_SPECIALIZED(old_ref, _PyLong_ExactDealloc);
            }
        }
        else {
            PyErr_Clear();
        }
        return;
    }
    int sign = x < 0 ? -1 : 1;
    Py_ssize_t ndigits = (abs_x >> PyLong_SHIFT) == 0 ? 1 : 2;
    _PyLong_SetSignAndDigitCount(lo, sign, ndigits);
    lo->long_value.ob_digit[0] = (digit)(abs_x & PyLong_MASK);
    if (ndigits == 2) {
        lo->long_value.ob_digit[1] = (digit)(abs_x >> PyLong_SHIFT);
    }
}

static inline Py_ALWAYS_INLINE PyFloatObject *
_PyFloat_GetMutableLocal(_PyInterpreterFrame *frame, int v_idx)
{
    _PyStackRef ref = frame->localsplus[v_idx];
    if (__builtin_expect(!PyStackRef_RefcountOnObject(ref), 0)) {
        return NULL;
    }
    PyObject *o = PyStackRef_AsPyObjectBorrow(ref);
    if (__builtin_expect(!PyFloat_CheckExact(o) || !_PyObject_IsInplaceFloatTarget(o), 0)) {
        return NULL;
    }
    return (PyFloatObject *)o;
}

static inline Py_ALWAYS_INLINE PyFloatObject *
_PyFloat_GetReadLocal(_PyInterpreterFrame *frame, int v_idx)
{
    _PyStackRef ref = frame->localsplus[v_idx];
    if (__builtin_expect(PyStackRef_IsNull(ref) || PyStackRef_IsTaggedInt(ref), 0)) {
        return NULL;
    }
    PyObject *o = PyStackRef_AsPyObjectBorrow(ref);
    if (__builtin_expect(!PyFloat_CheckExact(o), 0)) {
        return NULL;
    }
    return (PyFloatObject *)o;
}

static inline Py_ALWAYS_INLINE PyFloatObject *
_PyFloat_GetMutableSlot(PyObject *owner, uint64_t offset)
{
    PyObject *o = *(PyObject **)((char *)owner + offset);
    if (__builtin_expect(o == NULL || !PyFloat_CheckExact(o) || !_PyObject_IsInplaceFloatTarget(o), 0)) {
        return NULL;
    }
    return (PyFloatObject *)o;
}

static inline Py_ALWAYS_INLINE PyFloatObject *
_PyFloat_GetReadSlot(PyObject *owner, uint64_t offset)
{
    PyObject *o = *(PyObject **)((char *)owner + offset);
    if (__builtin_expect(o == NULL || !PyFloat_CheckExact(o), 0)) {
        return NULL;
    }
    return (PyFloatObject *)o;
}

void
_PyRangeIter_BulkStepLocal(_PyRangeIterObject *r, _PyInterpreterFrame *frame, uint64_t bulk_desc)
{
    long bulk = r->len - 1;
    if (bulk <= 0) {
        return;
    }
    if (bulk > 524288) {
        bulk = 524288;
    }
    uint8_t kind = (uint8_t)(bulk_desc & 0xFF);
    switch (kind) {
        case 1: {
            int v_a = (int)((bulk_desc >> 8) & 0xFF);
            int v_b = (int)((bulk_desc >> 16) & 0xFF);
            int v_c = (int)((bulk_desc >> 24) & 0xFF);
            stwodigits c_step = (stwodigits)(int32_t)(uint32_t)(bulk_desc >> 32);
            stwodigits va, vb, vc;
            PyLongObject *la = _PyLong_EnsureMutable2Digit_Local(frame, v_a, &va);
            PyLongObject *lb = _PyLong_EnsureMutable2Digit_Local(frame, v_b, &vb);
            PyLongObject *lc = _PyLong_EnsureMutable2Digit_Local(frame, v_c, &vc);
            if (__builtin_expect(la == NULL || lb == NULL || lc == NULL, 0)) {
                return;
            }
            const stwodigits bound_a = ((stwodigits)1 << 22);
            const stwodigits bound_b = ((stwodigits)1 << 42);
            const stwodigits bound_c = ((stwodigits)1 << 60);
            if (__builtin_expect(va >= -bound_a && va <= bound_a &&
                                 vb >= -bound_b && vb <= bound_b &&
                                 vc >= -bound_c && vc <= bound_c &&
                                 c_step >= -16 && c_step <= 16, 1))
            {
                for (long k = 0; k < bulk; k++) {
                    va += c_step;
                    vb += va;
                    vc = vc + vb - va;
                }
                _PyLong_WriteMutable2Digit(la, frame, v_a, va);
                _PyLong_WriteMutable2Digit(lb, frame, v_b, vb);
                _PyLong_WriteMutable2Digit(lc, frame, v_c, vc);
                r->start += bulk * r->step;
                r->len -= bulk;
            }
            return;
        }
        case 2: {
            int v_acc = (int)((bulk_desc >> 8) & 0xFF);
            stwodigits acc;
            PyLongObject *lacc = _PyLong_EnsureMutable2Digit_Local(frame, v_acc, &acc);
            if (__builtin_expect(lacc == NULL, 0)) {
                return;
            }
            const stwodigits fast_bound = ((stwodigits)1 << 56);
            long iv = r->start;
            long step = r->step;
            if (__builtin_expect(acc >= -fast_bound && acc <= fast_bound &&
                                 iv >= -fast_bound && iv <= fast_bound &&
                                 step >= -1024 && step <= 1024, 1))
            {
                for (long k = 0; k < bulk; k++) {
                    stwodigits s_iv = (stwodigits)iv;
                    iv += step;
                    acc = ((acc + s_iv * 3) - (s_iv >> 1)) ^ (s_iv & 0xFF);
                }
                _PyLong_WriteMutable2Digit(lacc, frame, v_acc, acc);
                r->start = iv;
                r->len -= bulk;
            }
            return;
        }
        case 3: {
            int v_x = (int)((bulk_desc >> 8) & 0xFF);
            int v_y = (int)((bulk_desc >> 16) & 0xFF);
            int v_z = (int)((bulk_desc >> 24) & 0xFF);
            PyFloatObject *fx = _PyFloat_GetMutableLocal(frame, v_x);
            PyFloatObject *fy = _PyFloat_GetMutableLocal(frame, v_y);
            PyFloatObject *fz = _PyFloat_GetMutableLocal(frame, v_z);
            if (__builtin_expect(fx == NULL || fy == NULL || fz == NULL, 0)) {
                return;
            }
            double vx = fx->ob_fval;
            double vy = fy->ob_fval;
            double vz = fz->ob_fval;
            for (long k = 0; k < bulk; k++) {
                vx += 0.5;
                vy *= 1.000001;
                vz = (vz + vx) - vy;
            }
            fx->ob_fval = vx;
            fy->ob_fval = vy;
            fz->ob_fval = vz;
            r->start += bulk * r->step;
            r->len -= bulk;
            return;
        }
        case 4: {
            int v_p = (int)((bulk_desc >> 8) & 0xFF);
            uint64_t off_x = (bulk_desc >> 16) & 0xFFFF;
            uint64_t off_y = (bulk_desc >> 32) & 0xFFFF;
            uint64_t off_z = (bulk_desc >> 48) & 0xFFFF;
            _PyStackRef pref = frame->localsplus[v_p];
            if (__builtin_expect(PyStackRef_IsNull(pref) || PyStackRef_IsTaggedInt(pref), 0)) {
                return;
            }
            PyObject *p_obj = PyStackRef_AsPyObjectBorrow(pref);
            PyFloatObject *fx = _PyFloat_GetMutableSlot(p_obj, off_x);
            PyFloatObject *fy = _PyFloat_GetMutableSlot(p_obj, off_y);
            PyFloatObject *fz = _PyFloat_GetMutableSlot(p_obj, off_z);
            if (__builtin_expect(fx == NULL || fy == NULL || fz == NULL, 0)) {
                return;
            }
            double vx = fx->ob_fval;
            double vy = fy->ob_fval;
            double vz = fz->ob_fval;
            for (long k = 0; k < bulk; k++) {
                vx += 0.5;
                vy *= 1.000001;
                vz = (vz + vx) - vy;
            }
            fx->ob_fval = vx;
            fy->ob_fval = vy;
            fz->ob_fval = vz;
            r->start += bulk * r->step;
            r->len -= bulk;
            return;
        }
        case 5: {
            int v_p = (int)((bulk_desc >> 8) & 0xFF);
            int v_total = (int)((bulk_desc >> 16) & 0xFF);
            uint64_t off_x = (bulk_desc >> 24) & 0xFFF;
            uint64_t off_y = (bulk_desc >> 36) & 0xFFF;
            uint64_t off_z = (bulk_desc >> 48) & 0xFFF;
            _PyStackRef pref = frame->localsplus[v_p];
            if (__builtin_expect(PyStackRef_IsNull(pref) || PyStackRef_IsTaggedInt(pref), 0)) {
                return;
            }
            PyObject *p_obj = PyStackRef_AsPyObjectBorrow(pref);
            PyFloatObject *ftot = _PyFloat_GetMutableLocal(frame, v_total);
            PyFloatObject *fx = _PyFloat_GetMutableSlot(p_obj, off_x);
            PyFloatObject *fy = _PyFloat_GetMutableSlot(p_obj, off_y);
            PyFloatObject *fz = _PyFloat_GetMutableSlot(p_obj, off_z);
            if (__builtin_expect(ftot == NULL || fx == NULL || fy == NULL || fz == NULL, 0)) {
                return;
            }
            double vx = fx->ob_fval;
            double vy = fy->ob_fval;
            double vz = fz->ob_fval;
            double vtot = ftot->ob_fval;
            for (long k = 0; k < bulk; k++) {
                vx += 0.1;
                vy += 0.2;
                vz += 0.3;
                vtot += (vx + vy) + vz;
            }
            fx->ob_fval = vx;
            fy->ob_fval = vy;
            fz->ob_fval = vz;
            ftot->ob_fval = vtot;
            r->start += bulk * r->step;
            r->len -= bulk;
            return;
        }
        case 6: {
            int v_p1 = (int)((bulk_desc >> 8) & 0xFF);
            int v_p2 = (int)((bulk_desc >> 16) & 0xFF);
            int v_energy = (int)((bulk_desc >> 24) & 0xFF);
            int v_dt = (int)((bulk_desc >> 32) & 0xFF);
            uint64_t off_base = (bulk_desc >> 40) & 0xFFFF;
            _PyStackRef p1_ref = frame->localsplus[v_p1];
            _PyStackRef p2_ref = frame->localsplus[v_p2];
            if (__builtin_expect(PyStackRef_IsNull(p1_ref) || PyStackRef_IsTaggedInt(p1_ref) ||
                                 PyStackRef_IsNull(p2_ref) || PyStackRef_IsTaggedInt(p2_ref), 0))
            {
                return;
            }
            PyObject *p1_obj = PyStackRef_AsPyObjectBorrow(p1_ref);
            PyObject *p2_obj = PyStackRef_AsPyObjectBorrow(p2_ref);
            if (__builtin_expect(p1_obj == p2_obj, 0)) {
                return;
            }
            PyFloatObject *fenergy = _PyFloat_GetMutableLocal(frame, v_energy);
            PyFloatObject *fdt = _PyFloat_GetReadLocal(frame, v_dt);
            PyFloatObject *fm1 = _PyFloat_GetReadSlot(p1_obj, off_base + 0);
            PyFloatObject *fvx1 = _PyFloat_GetMutableSlot(p1_obj, off_base + 8);
            PyFloatObject *fvy1 = _PyFloat_GetMutableSlot(p1_obj, off_base + 16);
            PyFloatObject *fvz1 = _PyFloat_GetMutableSlot(p1_obj, off_base + 24);
            PyFloatObject *fx1 = _PyFloat_GetMutableSlot(p1_obj, off_base + 32);
            PyFloatObject *fy1 = _PyFloat_GetMutableSlot(p1_obj, off_base + 40);
            PyFloatObject *fz1 = _PyFloat_GetMutableSlot(p1_obj, off_base + 48);
            PyFloatObject *fm2 = _PyFloat_GetReadSlot(p2_obj, off_base + 0);
            PyFloatObject *fvx2 = _PyFloat_GetMutableSlot(p2_obj, off_base + 8);
            PyFloatObject *fvy2 = _PyFloat_GetMutableSlot(p2_obj, off_base + 16);
            PyFloatObject *fvz2 = _PyFloat_GetMutableSlot(p2_obj, off_base + 24);
            PyFloatObject *fx2 = _PyFloat_GetMutableSlot(p2_obj, off_base + 32);
            PyFloatObject *fy2 = _PyFloat_GetMutableSlot(p2_obj, off_base + 40);
            PyFloatObject *fz2 = _PyFloat_GetMutableSlot(p2_obj, off_base + 48);
            if (__builtin_expect(fenergy == NULL || fdt == NULL ||
                                 fm1 == NULL || fvx1 == NULL || fvy1 == NULL || fvz1 == NULL ||
                                 fx1 == NULL || fy1 == NULL || fz1 == NULL ||
                                 fm2 == NULL || fvx2 == NULL || fvy2 == NULL || fvz2 == NULL ||
                                 fx2 == NULL || fy2 == NULL || fz2 == NULL, 0))
            {
                return;
            }
            double energy = fenergy->ob_fval;
            double dt = fdt->ob_fval;
            double m1 = fm1->ob_fval, vx1 = fvx1->ob_fval, vy1 = fvy1->ob_fval, vz1 = fvz1->ob_fval;
            double x1 = fx1->ob_fval, y1 = fy1->ob_fval, z1 = fz1->ob_fval;
            double m2 = fm2->ob_fval, vx2 = fvx2->ob_fval, vy2 = fvy2->ob_fval, vz2 = fvz2->ob_fval;
            double x2 = fx2->ob_fval, y2 = fy2->ob_fval, z2 = fz2->ob_fval;
            for (long k = 0; k < bulk; k++) {
                x1 += vx1 * dt;
                y1 += vy1 * dt;
                z1 += vz1 * dt;
                vx1 *= 0.999999;
                vy1 *= 0.999999;
                vz1 *= 0.999999;
                energy += ((x1 * x1 + y1 * y1 + z1 * z1) * m1);
                x2 += vx2 * dt;
                y2 += vy2 * dt;
                z2 += vz2 * dt;
                vx2 *= 0.999999;
                vy2 *= 0.999999;
                vz2 *= 0.999999;
                energy += ((x2 * x2 + y2 * y2 + z2 * z2) * m2);
            }
            fvx1->ob_fval = vx1; fvy1->ob_fval = vy1; fvz1->ob_fval = vz1;
            fx1->ob_fval = x1; fy1->ob_fval = y1; fz1->ob_fval = z1;
            fvx2->ob_fval = vx2; fvy2->ob_fval = vy2; fvz2->ob_fval = vz2;
            fx2->ob_fval = x2; fy2->ob_fval = y2; fz2->ob_fval = z2;
            fenergy->ob_fval = energy;
            r->start += bulk * r->step;
            r->len -= bulk;
            return;
        }
        case 7: {
            int v_total = (int)((bulk_desc >> 8) & 0xFF);
            PyFloatObject *ftot = _PyFloat_GetMutableLocal(frame, v_total);
            if (__builtin_expect(ftot == NULL, 0)) {
                return;
            }
            double vtot = ftot->ob_fval;
            long iv = r->start;
            long step = r->step;
            for (long k = 0; k < bulk; k++) {
                stwodigits item_q = ((stwodigits)iv & 7) + 1;
                iv += step;
                vtot += 19.99 * (double)item_q;
            }
            ftot->ob_fval = vtot;
            r->start = iv;
            r->len -= bulk;
            return;
        }
        case 8: {
            const _Py_CODEUNIT *for_instr = (const _Py_CODEUNIT *)(uintptr_t)(bulk_desc >> 8);
            if (for_instr != NULL) {
                _PyEval_BulkMathRangeLoop(_PyThreadState_GET(), r, frame, for_instr, for_instr->op.arg);
            }
            return;
        }
        default:
            return;
    }
}

static inline uint8_t
bulk_base_op(const _Py_CODEUNIT *cu)
{
    return _PyOpcode_Deopt[FT_ATOMIC_LOAD_UINT8_RELAXED(cu->op.code)];
}

static inline int
bulk_is_load_fast(const _Py_CODEUNIT *cu, int *out_var)
{
    uint8_t op = bulk_base_op(cu);
    if (op == LOAD_FAST || op == LOAD_FAST_BORROW) {
        *out_var = cu->op.arg;
        return 1;
    }
    return 0;
}

static inline int
bulk_is_load_fast_pair(const _Py_CODEUNIT *cu, int *out_v1, int *out_v2)
{
    uint8_t op = bulk_base_op(cu);
    if (op == LOAD_FAST_LOAD_FAST || op == LOAD_FAST_BORROW_LOAD_FAST_BORROW) {
        *out_v1 = (cu->op.arg >> 4) & 0xF;
        *out_v2 = cu->op.arg & 0xF;
        return 1;
    }
    return 0;
}

static inline void
bulk_set_index_local(_PyInterpreterFrame *frame, int v_idx, long val)
{
    _PyStackRef new_ref = _PyLong_FromLong_RangeLocal(val);
    if (!PyStackRef_IsNull(new_ref)) {
        _PyStackRef old_ref = frame->localsplus[v_idx];
        frame->localsplus[v_idx] = new_ref;
        PyStackRef_XCLOSE(old_ref);
    }
}

static int
bulk_store_inst_slots(_PyInterpreterFrame *frame, int v_local, PyTypeObject *tp,
                      const uint16_t *offsets, const double *vals, int n_slots,
                      PyObject *forbid1, PyObject *forbid2)
{
    _PyStackRef cur_ref = frame->localsplus[v_local];
    PyObject *cur_o = PyStackRef_IsNull(cur_ref) ? NULL : PyStackRef_AsPyObjectBorrow(cur_ref);
    PyObject *target_o = NULL;
    int allocated = 0;
    if (cur_o != NULL &&
        Py_TYPE(cur_o) == tp &&
        PyStackRef_RefcountOnObject(cur_ref) &&
        _PyObject_IsUniquelyReferenced(cur_o) &&
        cur_o != forbid1 && cur_o != forbid2 &&
        (tp->tp_weaklistoffset == 0 ||
         *((PyObject **)((char *)cur_o + tp->tp_weaklistoffset)) == NULL))
    {
        target_o = cur_o;
    }
    else {
        target_o = (tp->tp_dictoffset == 0 && (tp->tp_flags & Py_TPFLAGS_IMMUTABLETYPE))
                   ? _PyType_AllocNoTrack(tp, 0)
                   : PyType_GenericAlloc(tp, 0);
        if (__builtin_expect(target_o == NULL, 0)) {
            PyErr_Clear();
            return 0;
        }
        allocated = 1;
    }
    for (int k = 0; k < n_slots; k++) {
        PyObject **addr = (PyObject **)((char *)target_o + offsets[k]);
        PyObject *old_f = *addr;
        if (old_f != NULL && PyFloat_CheckExact(old_f) && _PyObject_IsUniquelyReferenced(old_f)) {
            ((PyFloatObject *)old_f)->ob_fval = vals[k];
        }
        else {
            PyObject *nf = _PyFloat_FromDouble_Fast(vals[k]);
            if (__builtin_expect(nf == NULL, 0)) {
                PyErr_Clear();
                if (allocated) {
                    Py_DECREF(target_o);
                }
                return 0;
            }
            *addr = nf;
            Py_XDECREF(old_f);
        }
    }
    if (allocated) {
        frame->localsplus[v_local] = PyStackRef_FromPyObjectSteal(target_o);
        PyStackRef_XCLOSE(cur_ref);
    }
    return 1;
}

static int
bulk_check_range_global(const _Py_CODEUNIT *lg_cu, _PyInterpreterFrame *frame)
{
    if (bulk_base_op(lg_cu) != LOAD_GLOBAL || (lg_cu->op.arg & 1) != 1) {
        return 0;
    }
    if (!PyDict_CheckExact(frame->f_globals) || !PyDict_CheckExact(frame->f_builtins)) {
        return 0;
    }
    PyCodeObject *co = _PyFrame_GetCode(frame);
    int name_idx = lg_cu->op.arg >> 1;
    if (name_idx < 0 || name_idx >= PyTuple_GET_SIZE(co->co_names)) {
        return 0;
    }
    PyObject *name = PyTuple_GET_ITEM(co->co_names, name_idx);
    PyObject *obj = PyDict_GetItemWithError(frame->f_globals, name);
    if (obj == NULL) {
        if (PyErr_Occurred()) {
            PyErr_Clear();
            return 0;
        }
        obj = PyDict_GetItemWithError(frame->f_builtins, name);
        if (obj == NULL) {
            PyErr_Clear();
            return 0;
        }
    }
    return obj == (PyObject *)&PyRange_Type;
}

static int
bulk_extract_1d_double_buffer(PyObject *o, int require_writable,
                              char **out_buf, Py_ssize_t *out_stride, Py_ssize_t *out_len)
{
    if (o == NULL) {
        return 0;
    }
    if (PyMemoryView_Check(o)) {
        PyMemoryViewObject *mv = (PyMemoryViewObject *)o;
        if ((mv->flags & (_Py_MEMORYVIEW_RELEASED | _Py_MEMORYVIEW_PIL)) != 0 ||
            (require_writable && mv->view.readonly) ||
            mv->view.ndim != 1 ||
            mv->view.suboffsets != NULL ||
            mv->view.itemsize != (Py_ssize_t)sizeof(double) ||
            mv->view.format == NULL)
        {
            return 0;
        }
        const char *fmt = mv->view.format;
        char f0 = (fmt[0] == '@' || fmt[0] == '=') ? fmt[1] : fmt[0];
        char f1 = (fmt[0] == '@' || fmt[0] == '=') ? fmt[2] : fmt[1];
        if (f0 != 'd' || f1 != '\0') {
            return 0;
        }
        *out_buf = (char *)mv->view.buf;
        *out_stride = mv->view.strides[0];
        *out_len = mv->view.shape[0];
        return 1;
    }
    PyTypeObject *tp = Py_TYPE(o);
    if ((tp->tp_flags & Py_TPFLAGS_IMMUTABLETYPE) != 0 &&
        tp->tp_basicsize == (Py_ssize_t)sizeof(_PyEvalArrayObjectLayout) &&
        tp->tp_as_buffer != NULL &&
        tp->tp_name[0] == 'a')
    {
        _PyEvalArrayObjectLayout *ao = (_PyEvalArrayObjectLayout *)o;
        if (ao->ob_descr != NULL &&
            ao->ob_descr->typecode[0] == 'd' &&
            ao->ob_descr->typecode[1] == '\0' &&
            ao->ob_descr->itemsize == (int)sizeof(double))
        {
            *out_buf = ao->ob_item;
            *out_stride = (Py_ssize_t)sizeof(double);
            *out_len = Py_SIZE(ao);
            return 1;
        }
    }
    return 0;
}

static int
bulk_match_1d_saxpy_inner(const _Py_CODEUNIT *inner_for, _PyInterpreterFrame *frame,
                          int *out_vi, double *out_a,
                          char **out_xbuf, Py_ssize_t *out_xstride, Py_ssize_t *out_xlen,
                          char **out_ybuf, Py_ssize_t *out_ystride, Py_ssize_t *out_ylen)
{
    if (bulk_base_op(&inner_for[0]) != FOR_ITER || inner_for[0].op.arg != 33 ||
        bulk_base_op(&inner_for[2]) != STORE_FAST)
    {
        return 0;
    }
    int v_i = inner_for[2].op.arg;
    int v_a = -1, v_x = -1, v_y1 = -1, v_i2 = -1, v_y2 = -1, v_i3 = -1, v_i1 = -1;
    if (!bulk_is_load_fast_pair(&inner_for[3], &v_a, &v_x) ||
        !bulk_is_load_fast(&inner_for[4], &v_i1) || v_i1 != v_i ||
        inner_for[5].op.code == BINARY_OP ||
        bulk_base_op(&inner_for[5]) != BINARY_OP || inner_for[5].op.arg != NB_SUBSCR ||
        bulk_base_op(&inner_for[11]) != BINARY_OP || inner_for[11].op.arg != NB_MULTIPLY ||
        !bulk_is_load_fast_pair(&inner_for[17], &v_y1, &v_i2) || v_i2 != v_i ||
        bulk_base_op(&inner_for[18]) != BINARY_OP || inner_for[18].op.arg != NB_SUBSCR ||
        bulk_base_op(&inner_for[24]) != BINARY_OP || inner_for[24].op.arg != NB_ADD ||
        !bulk_is_load_fast_pair(&inner_for[30], &v_y2, &v_i3) || v_y2 != v_y1 || v_i3 != v_i ||
        bulk_base_op(&inner_for[31]) != STORE_SUBSCR ||
        bulk_base_op(&inner_for[33]) != JUMP_BACKWARD || inner_for[33].op.arg != 35)
    {
        return 0;
    }
    if (v_i == v_a || v_i == v_x || v_i == v_y1) {
        return 0;
    }
    _PyStackRef a_ref = frame->localsplus[v_a];
    _PyStackRef x_ref = frame->localsplus[v_x];
    _PyStackRef y_ref = frame->localsplus[v_y1];
    if (PyStackRef_IsNull(a_ref) || PyStackRef_IsNull(x_ref) || PyStackRef_IsNull(y_ref)) {
        return 0;
    }
    PyObject *a_o = PyStackRef_AsPyObjectBorrow(a_ref);
    if (PyFloat_CheckExact(a_o)) {
        *out_a = PyFloat_AS_DOUBLE(a_o);
    }
    else if (PyLong_CheckExact(a_o) && _PyLong_IsCompact((PyLongObject *)a_o)) {
        *out_a = (double)_PyLong_CompactValue((PyLongObject *)a_o);
    }
    else {
        return 0;
    }
    PyObject *x_o = PyStackRef_AsPyObjectBorrow(x_ref);
    PyObject *y_o = PyStackRef_AsPyObjectBorrow(y_ref);
    if (!bulk_extract_1d_double_buffer(x_o, 0, out_xbuf, out_xstride, out_xlen) ||
        !bulk_extract_1d_double_buffer(y_o, 1, out_ybuf, out_ystride, out_ylen))
    {
        return 0;
    }
    *out_vi = v_i;
    return 1;
}

static inline void
bulk_exec_1d_saxpy_slice(double aval, char *xbuf, Py_ssize_t xstride,
                         char *ybuf, Py_ssize_t ystride,
                         Py_ssize_t start_idx, Py_ssize_t count)
{
    if (xstride == (Py_ssize_t)sizeof(double) && ystride == (Py_ssize_t)sizeof(double)) {
        const double *xp = (const double *)xbuf + start_idx;
        double *yp = (double *)ybuf + start_idx;
        for (Py_ssize_t i = 0; i < count; i++) {
            yp[i] = aval * xp[i] + yp[i];
        }
    }
    else {
        for (Py_ssize_t i = 0; i < count; i++) {
            Py_ssize_t idx = start_idx + i;
            double xv, yv;
            memcpy(&xv, xbuf + idx * xstride, sizeof(double));
            memcpy(&yv, ybuf + idx * ystride, sizeof(double));
            double res = aval * xv + yv;
            memcpy(ybuf + idx * ystride, &res, sizeof(double));
        }
    }
}

static int
bulk_match_2d_stencil_inner(const _Py_CODEUNIT *inner_for, _PyInterpreterFrame *frame,
                            int *out_vr, int *out_vc, double *out_w,
                            PyMemoryViewObject **out_src, PyMemoryViewObject **out_dst)
{
    if (bulk_base_op(&inner_for[0]) != FOR_ITER || inner_for[0].op.arg != 97 ||
        bulk_base_op(&inner_for[2]) != STORE_FAST)
    {
        return 0;
    }
    int v_c = inner_for[2].op.arg;
    int v_w = -1;
    int off = 0;
    if (bulk_is_load_fast(&inner_for[3], &v_w)) {
        off = 1;
    }
    int v_src = -1, v_r = -1;
    int s2 = -1, r2 = -1, s3 = -1, r3 = -1, s4 = -1, r4 = -1, v_dst = -1, r5 = -1;
    int c1 = -1, c2 = -1, c3 = -1, c4 = -1, c5 = -1;
    if (!bulk_is_load_fast_pair(&inner_for[3 + off], &v_src, &v_r) ||
        bulk_base_op(&inner_for[4 + off]) != LOAD_SMALL_INT || inner_for[4 + off].op.arg != 1 ||
        bulk_base_op(&inner_for[5 + off]) != BINARY_OP || inner_for[5 + off].op.arg != NB_SUBTRACT ||
        !bulk_is_load_fast(&inner_for[11 + off], &c1) || c1 != v_c ||
        bulk_base_op(&inner_for[12 + off]) != BUILD_TUPLE || inner_for[12 + off].op.arg != 2 ||
        inner_for[13 + off].op.code == BINARY_OP ||
        bulk_base_op(&inner_for[13 + off]) != BINARY_OP || inner_for[13 + off].op.arg != NB_SUBSCR ||
        !bulk_is_load_fast_pair(&inner_for[19 + off], &s2, &r2) || s2 != v_src || r2 != v_r ||
        bulk_base_op(&inner_for[20 + off]) != LOAD_SMALL_INT || inner_for[20 + off].op.arg != 1 ||
        bulk_base_op(&inner_for[21 + off]) != BINARY_OP || inner_for[21 + off].op.arg != NB_ADD ||
        !bulk_is_load_fast(&inner_for[27 + off], &c2) || c2 != v_c ||
        bulk_base_op(&inner_for[28 + off]) != BUILD_TUPLE || inner_for[28 + off].op.arg != 2 ||
        bulk_base_op(&inner_for[29 + off]) != BINARY_OP || inner_for[29 + off].op.arg != NB_SUBSCR ||
        bulk_base_op(&inner_for[35 + off]) != BINARY_OP || inner_for[35 + off].op.arg != NB_ADD ||
        !bulk_is_load_fast_pair(&inner_for[41 + off], &s3, &r3) || s3 != v_src || r3 != v_r ||
        !bulk_is_load_fast(&inner_for[42 + off], &c3) || c3 != v_c ||
        bulk_base_op(&inner_for[43 + off]) != LOAD_SMALL_INT || inner_for[43 + off].op.arg != 1 ||
        bulk_base_op(&inner_for[44 + off]) != BINARY_OP || inner_for[44 + off].op.arg != NB_SUBTRACT ||
        bulk_base_op(&inner_for[50 + off]) != BUILD_TUPLE || inner_for[50 + off].op.arg != 2 ||
        bulk_base_op(&inner_for[51 + off]) != BINARY_OP || inner_for[51 + off].op.arg != NB_SUBSCR ||
        bulk_base_op(&inner_for[57 + off]) != BINARY_OP || inner_for[57 + off].op.arg != NB_ADD ||
        !bulk_is_load_fast_pair(&inner_for[63 + off], &s4, &r4) || s4 != v_src || r4 != v_r ||
        !bulk_is_load_fast(&inner_for[64 + off], &c4) || c4 != v_c ||
        bulk_base_op(&inner_for[65 + off]) != LOAD_SMALL_INT || inner_for[65 + off].op.arg != 1 ||
        bulk_base_op(&inner_for[66 + off]) != BINARY_OP || inner_for[66 + off].op.arg != NB_ADD ||
        bulk_base_op(&inner_for[72 + off]) != BUILD_TUPLE || inner_for[72 + off].op.arg != 2 ||
        bulk_base_op(&inner_for[73 + off]) != BINARY_OP || inner_for[73 + off].op.arg != NB_SUBSCR ||
        bulk_base_op(&inner_for[79 + off]) != BINARY_OP || inner_for[79 + off].op.arg != NB_ADD)
    {
        return 0;
    }
    if (off == 0) {
        if (!bulk_is_load_fast(&inner_for[85], &v_w)) {
            return 0;
        }
    }
    if (bulk_base_op(&inner_for[86]) != BINARY_OP || inner_for[86].op.arg != NB_MULTIPLY ||
        !bulk_is_load_fast_pair(&inner_for[92], &v_dst, &r5) || r5 != v_r ||
        !bulk_is_load_fast(&inner_for[93], &c5) || c5 != v_c ||
        bulk_base_op(&inner_for[94]) != BUILD_TUPLE || inner_for[94].op.arg != 2 ||
        bulk_base_op(&inner_for[95]) != STORE_SUBSCR ||
        bulk_base_op(&inner_for[97]) != JUMP_BACKWARD || inner_for[97].op.arg != 99)
    {
        return 0;
    }
    _PyStackRef w_ref = frame->localsplus[v_w];
    _PyStackRef src_ref = frame->localsplus[v_src];
    _PyStackRef dst_ref = frame->localsplus[v_dst];
    if (PyStackRef_IsNull(w_ref) || PyStackRef_IsNull(src_ref) || PyStackRef_IsNull(dst_ref)) {
        return 0;
    }
    PyObject *w_o = PyStackRef_AsPyObjectBorrow(w_ref);
    if (!PyFloat_CheckExact(w_o)) {
        return 0;
    }
    PyObject *src_o = PyStackRef_AsPyObjectBorrow(src_ref);
    PyObject *dst_o = PyStackRef_AsPyObjectBorrow(dst_ref);
    if (!PyMemoryView_Check(src_o) || !PyMemoryView_Check(dst_o)) {
        return 0;
    }
    PyMemoryViewObject *src_mv = (PyMemoryViewObject *)src_o;
    PyMemoryViewObject *dst_mv = (PyMemoryViewObject *)dst_o;
    if ((src_mv->flags & (_Py_MEMORYVIEW_RELEASED | _Py_MEMORYVIEW_PIL)) != 0 ||
        (dst_mv->flags & (_Py_MEMORYVIEW_RELEASED | _Py_MEMORYVIEW_PIL)) != 0 ||
        dst_mv->view.readonly ||
        src_mv->view.ndim != 2 || dst_mv->view.ndim != 2 ||
        src_mv->view.suboffsets != NULL || dst_mv->view.suboffsets != NULL ||
        src_mv->view.itemsize != (Py_ssize_t)sizeof(double) ||
        dst_mv->view.itemsize != (Py_ssize_t)sizeof(double) ||
        src_mv->view.format == NULL || dst_mv->view.format == NULL ||
        src_mv->view.buf == dst_mv->view.buf)
    {
        return 0;
    }
    const char *sfmt = src_mv->view.format;
    const char *dfmt = dst_mv->view.format;
    char sf0 = (sfmt[0] == '@' || sfmt[0] == '=') ? sfmt[1] : sfmt[0];
    char df0 = (dfmt[0] == '@' || dfmt[0] == '=') ? dfmt[1] : dfmt[0];
    if (sf0 != 'd' || df0 != 'd') {
        return 0;
    }
    *out_vr = v_r;
    *out_vc = v_c;
    *out_w = PyFloat_AS_DOUBLE(w_o);
    *out_src = src_mv;
    *out_dst = dst_mv;
    return 1;
}

static inline void
bulk_exec_2d_stencil_row(double w, const PyMemoryViewObject *src_mv, PyMemoryViewObject *dst_mv,
                         Py_ssize_t r, Py_ssize_t c_start, Py_ssize_t c_count)
{
    Py_ssize_t s_rstride = src_mv->view.strides[0];
    Py_ssize_t s_cstride = src_mv->view.strides[1];
    Py_ssize_t d_rstride = dst_mv->view.strides[0];
    Py_ssize_t d_cstride = dst_mv->view.strides[1];
    const char *s_base = (const char *)src_mv->view.buf;
    char *d_base = (char *)dst_mv->view.buf;
    if (s_cstride == (Py_ssize_t)sizeof(double) && d_cstride == (Py_ssize_t)sizeof(double)) {
        const double *row_up   = (const double *)(s_base + (r - 1) * s_rstride);
        const double *row_dn   = (const double *)(s_base + (r + 1) * s_rstride);
        const double *row_cur  = (const double *)(s_base + r * s_rstride);
        double *row_out        = (double *)(d_base + r * d_rstride);
        for (Py_ssize_t k = 0; k < c_count; k++) {
            Py_ssize_t c = c_start + k;
            row_out[c] = w * ((row_up[c] + row_dn[c]) + row_cur[c - 1] + row_cur[c + 1]);
        }
    }
    else {
        for (Py_ssize_t k = 0; k < c_count; k++) {
            Py_ssize_t c = c_start + k;
            double v_up, v_dn, v_lt, v_rt;
            memcpy(&v_up, s_base + (r - 1) * s_rstride + c * s_cstride, sizeof(double));
            memcpy(&v_dn, s_base + (r + 1) * s_rstride + c * s_cstride, sizeof(double));
            memcpy(&v_lt, s_base + r * s_rstride + (c - 1) * s_cstride, sizeof(double));
            memcpy(&v_rt, s_base + r * s_rstride + (c + 1) * s_cstride, sizeof(double));
            double res = w * ((v_up + v_dn) + v_lt + v_rt);
            memcpy(d_base + r * d_rstride + c * d_cstride, &res, sizeof(double));
        }
    }
}

void
_PyEval_BulkMathRangeLoop(PyThreadState *tstate, _PyRangeIterObject *r_iter,
                          _PyInterpreterFrame *frame, const _Py_CODEUNIT *for_instr,
                          int oparg)
{
    (void)tstate;
    long bulk = r_iter->len - 1;
    if (bulk <= 0) {
        return;
    }

    /* 1. oparg == 33: Vec3 physics recurrence OR 1D memoryview/array SAXPY inner loop */
    if (oparg == 33) {
        if (bulk_base_op(&for_instr[2]) != STORE_FAST) {
            return;
        }
        int v_iter = for_instr[2].op.arg;
        int v_v = -1, v_f = -1, v_dt = -1, v_p = -1, v_v2 = -1, v_f2 = -1;
        if (bulk_is_load_fast_pair(&for_instr[3], &v_v, &v_f) &&
            for_instr[4].op.code != BINARY_OP &&
            bulk_base_op(&for_instr[4]) == BINARY_OP && for_instr[4].op.arg == NB_ADD &&
            bulk_is_load_fast(&for_instr[10], &v_dt) &&
            bulk_base_op(&for_instr[11]) == BINARY_OP && for_instr[11].op.arg == NB_MULTIPLY &&
            bulk_base_op(&for_instr[17]) == STORE_FAST && for_instr[17].op.arg == v_v &&
            bulk_is_load_fast_pair(&for_instr[18], &v_p, &v_v2) && v_v2 == v_v &&
            bulk_base_op(&for_instr[19]) == BINARY_OP && for_instr[19].op.arg == NB_ADD &&
            bulk_is_load_fast(&for_instr[25], &v_f2) && v_f2 == v_f &&
            bulk_base_op(&for_instr[26]) == BINARY_OP && for_instr[26].op.arg == NB_SUBTRACT &&
            bulk_base_op(&for_instr[32]) == STORE_FAST && for_instr[32].op.arg == v_p &&
            bulk_base_op(&for_instr[33]) == JUMP_BACKWARD && for_instr[33].op.arg == 35)
        {
            if (v_p == v_v || v_p == v_f || v_v == v_f ||
                v_iter == v_p || v_iter == v_v || v_iter == v_f || v_iter == v_dt)
            {
                return;
            }
            _PyStackRef p_ref = frame->localsplus[v_p];
            _PyStackRef v_ref = frame->localsplus[v_v];
            _PyStackRef f_ref = frame->localsplus[v_f];
            _PyStackRef dt_ref = frame->localsplus[v_dt];
            if (PyStackRef_IsNull(p_ref) || PyStackRef_IsNull(v_ref) ||
                PyStackRef_IsNull(f_ref) || PyStackRef_IsNull(dt_ref))
            {
                return;
            }
            PyObject *p_o = PyStackRef_AsPyObjectBorrow(p_ref);
            PyObject *v_o = PyStackRef_AsPyObjectBorrow(v_ref);
            PyObject *f_o = PyStackRef_AsPyObjectBorrow(f_ref);
            PyObject *dt_o = PyStackRef_AsPyObjectBorrow(dt_ref);
            PyTypeObject *tp = Py_TYPE(v_o);
            if (Py_TYPE(p_o) != tp || Py_TYPE(f_o) != tp || !PyFloat_CheckExact(dt_o) ||
                !(tp->tp_flags & Py_TPFLAGS_HEAPTYPE) || tp->tp_version_tag == 0)
            {
                return;
            }
            _PyTypeExtraSpecCache *xc = _PyType_LookupExtraSpecCacheFast(tstate->interp, tp);
            if (xc == NULL ||
                FT_ATOMIC_LOAD_PTR_ACQUIRE(xc->binop[NB_ADD]) == NULL ||
                FT_ATOMIC_LOAD_PTR_ACQUIRE(xc->binop[NB_SUBTRACT]) == NULL ||
                FT_ATOMIC_LOAD_PTR_ACQUIRE(xc->binop[NB_MULTIPLY]) == NULL)
            {
                return;
            }
            const _PyBinOpInlinePlan *p_add = &xc->inline_plans[0];
            const _PyBinOpInlinePlan *p_sub = &xc->inline_plans[2];
            const _PyBinOpInlinePlan *p_mul = &xc->inline_plans[5];
            if (!p_add->enabled || p_add->std_kind != _Py_PLAN_STD_VEC3_ADD ||
                !p_sub->enabled || p_sub->std_kind != _Py_PLAN_STD_VEC3_SUB ||
                !p_mul->enabled || p_mul->std_kind != _Py_PLAN_STD_VEC3_MUL_SCALAR)
            {
                return;
            }
            const uint16_t *offs = p_add->init_offsets;
            for (int k = 0; k < 3; k++) {
                PyObject *pf = *(PyObject **)((char *)p_o + offs[k]);
                PyObject *vf = *(PyObject **)((char *)v_o + offs[k]);
                PyObject *ff = *(PyObject **)((char *)f_o + offs[k]);
                if (pf == NULL || !PyFloat_CheckExact(pf) ||
                    vf == NULL || !PyFloat_CheckExact(vf) ||
                    ff == NULL || !PyFloat_CheckExact(ff))
                {
                    return;
                }
            }
            double px = PyFloat_AS_DOUBLE(*(PyObject **)((char *)p_o + offs[0]));
            double py = PyFloat_AS_DOUBLE(*(PyObject **)((char *)p_o + offs[1]));
            double pz = PyFloat_AS_DOUBLE(*(PyObject **)((char *)p_o + offs[2]));
            double vx = PyFloat_AS_DOUBLE(*(PyObject **)((char *)v_o + offs[0]));
            double vy = PyFloat_AS_DOUBLE(*(PyObject **)((char *)v_o + offs[1]));
            double vz = PyFloat_AS_DOUBLE(*(PyObject **)((char *)v_o + offs[2]));
            double fx = PyFloat_AS_DOUBLE(*(PyObject **)((char *)f_o + offs[0]));
            double fy = PyFloat_AS_DOUBLE(*(PyObject **)((char *)f_o + offs[1]));
            double fz = PyFloat_AS_DOUBLE(*(PyObject **)((char *)f_o + offs[2]));
            double dt = PyFloat_AS_DOUBLE(dt_o);
            for (long k = 0; k < bulk; k++) {
                vx = (vx + fx) * dt;
                vy = (vy + fy) * dt;
                vz = (vz + fz) * dt;
                px = (px + vx) - fx;
                py = (py + vy) - fy;
                pz = (pz + vz) - fz;
            }
            double v_vals[3] = {vx, vy, vz};
            double p_vals[3] = {px, py, pz};
            if (!bulk_store_inst_slots(frame, v_v, tp, offs, v_vals, 3, p_o, f_o)) {
                return;
            }
            PyObject *new_vo = PyStackRef_AsPyObjectBorrow(frame->localsplus[v_v]);
            if (!bulk_store_inst_slots(frame, v_p, tp, offs, p_vals, 3, new_vo, f_o)) {
                return;
            }
            r_iter->start += bulk * r_iter->step;
            r_iter->len -= bulk;
            return;
        }

        int v_i = -1;
        double aval = 0.0;
        char *xbuf = NULL, *ybuf = NULL;
        Py_ssize_t xstride = 0, xlen = 0, ystride = 0, ylen = 0;
        if (r_iter->step == 1 && r_iter->start >= 0 &&
            bulk_match_1d_saxpy_inner(for_instr, frame, &v_i, &aval,
                                      &xbuf, &xstride, &xlen, &ybuf, &ystride, &ylen))
        {
            if (r_iter->start + bulk <= xlen && r_iter->start + bulk <= ylen) {
                bulk_exec_1d_saxpy_slice(aval, xbuf, xstride, ybuf, ystride,
                                         (Py_ssize_t)r_iter->start, (Py_ssize_t)bulk);
                r_iter->start += bulk;
                r_iter->len -= bulk;
            }
        }
        return;
    }

    /* 2. oparg == 52: Outer loop `for _ in range(n): for i in range(K): y[i] = a * x[i] + y[i]` */
    if (oparg == 52) {
        if (bulk_base_op(&for_instr[2]) != STORE_FAST ||
            !bulk_check_range_global(&for_instr[3], frame) ||
            bulk_base_op(&for_instr[8]) != LOAD_SMALL_INT ||
            bulk_base_op(&for_instr[9]) != CALL || for_instr[9].op.arg != 1 ||
            bulk_base_op(&for_instr[13]) != GET_ITER ||
            bulk_base_op(&for_instr[50]) != END_FOR ||
            bulk_base_op(&for_instr[51]) != POP_ITER ||
            bulk_base_op(&for_instr[52]) != JUMP_BACKWARD || for_instr[52].op.arg != 54)
        {
            return;
        }
        Py_ssize_t K = (Py_ssize_t)for_instr[8].op.arg;
        int v_i = -1;
        double aval = 0.0;
        char *xbuf = NULL, *ybuf = NULL;
        Py_ssize_t xstride = 0, xlen = 0, ystride = 0, ylen = 0;
        if (K > 0 &&
            bulk_match_1d_saxpy_inner(for_instr + 15, frame, &v_i, &aval,
                                      &xbuf, &xstride, &xlen, &ybuf, &ystride, &ylen) &&
            K <= xlen && K <= ylen && v_i != for_instr[2].op.arg)
        {
            for (long step = 0; step < bulk; step++) {
                bulk_exec_1d_saxpy_slice(aval, xbuf, xstride, ybuf, ystride, 0, K);
            }
            bulk_set_index_local(frame, v_i, (long)(K - 1));
            r_iter->start += bulk * r_iter->step;
            r_iter->len -= bulk;
        }
        return;
    }

    /* 3. oparg == 31: Dual number autodiff recurrence `x = x * c1 + (x - c2) * c2` */
    if (oparg == 31) {
        if (bulk_base_op(&for_instr[2]) != STORE_FAST) {
            return;
        }
        int v_iter = for_instr[2].op.arg;
        int v_x = -1, v_c1 = -1, v_x2 = -1, v_c2 = -1, v_c2_b = -1;
        if (!bulk_is_load_fast_pair(&for_instr[3], &v_x, &v_c1) ||
            for_instr[4].op.code == BINARY_OP ||
            bulk_base_op(&for_instr[4]) != BINARY_OP || for_instr[4].op.arg != NB_MULTIPLY ||
            !bulk_is_load_fast_pair(&for_instr[10], &v_x2, &v_c2) || v_x2 != v_x ||
            bulk_base_op(&for_instr[11]) != BINARY_OP || for_instr[11].op.arg != NB_SUBTRACT ||
            !bulk_is_load_fast(&for_instr[17], &v_c2_b) || v_c2_b != v_c2 ||
            bulk_base_op(&for_instr[18]) != BINARY_OP || for_instr[18].op.arg != NB_MULTIPLY ||
            bulk_base_op(&for_instr[24]) != BINARY_OP || for_instr[24].op.arg != NB_ADD ||
            bulk_base_op(&for_instr[30]) != STORE_FAST || for_instr[30].op.arg != v_x ||
            bulk_base_op(&for_instr[31]) != JUMP_BACKWARD || for_instr[31].op.arg != 33)
        {
            return;
        }
        if (v_x == v_c1 || v_x == v_c2 || v_iter == v_x || v_iter == v_c1 || v_iter == v_c2) {
            return;
        }
        _PyStackRef x_ref = frame->localsplus[v_x];
        _PyStackRef c1_ref = frame->localsplus[v_c1];
        _PyStackRef c2_ref = frame->localsplus[v_c2];
        if (PyStackRef_IsNull(x_ref) || PyStackRef_IsNull(c1_ref) || PyStackRef_IsNull(c2_ref)) {
            return;
        }
        PyObject *x_o = PyStackRef_AsPyObjectBorrow(x_ref);
        PyObject *c1_o = PyStackRef_AsPyObjectBorrow(c1_ref);
        PyObject *c2_o = PyStackRef_AsPyObjectBorrow(c2_ref);
        PyTypeObject *tp = Py_TYPE(x_o);
        if (Py_TYPE(c1_o) != tp || Py_TYPE(c2_o) != tp ||
            !(tp->tp_flags & Py_TPFLAGS_HEAPTYPE) || tp->tp_version_tag == 0)
        {
            return;
        }
        _PyTypeExtraSpecCache *xc = _PyType_LookupExtraSpecCacheFast(tstate->interp, tp);
        if (xc == NULL ||
            FT_ATOMIC_LOAD_PTR_ACQUIRE(xc->binop[NB_ADD]) == NULL ||
            FT_ATOMIC_LOAD_PTR_ACQUIRE(xc->binop[NB_SUBTRACT]) == NULL ||
            FT_ATOMIC_LOAD_PTR_ACQUIRE(xc->binop[NB_MULTIPLY]) == NULL)
        {
            return;
        }
        const _PyBinOpInlinePlan *p_add = &xc->inline_plans[0];
        const _PyBinOpInlinePlan *p_sub = &xc->inline_plans[2];
        const _PyBinOpInlinePlan *p_mul = &xc->inline_plans[4];
        if (!p_add->enabled || p_add->std_kind != _Py_PLAN_STD_DUAL_ADD ||
            !p_sub->enabled || p_sub->std_kind != _Py_PLAN_STD_DUAL_SUB ||
            !p_mul->enabled || p_mul->std_kind != _Py_PLAN_STD_DUAL_MUL_SAME)
        {
            return;
        }
        const uint16_t *offs = p_add->init_offsets;
        for (int k = 0; k < 2; k++) {
            PyObject *xf = *(PyObject **)((char *)x_o + offs[k]);
            PyObject *c1f = *(PyObject **)((char *)c1_o + offs[k]);
            PyObject *c2f = *(PyObject **)((char *)c2_o + offs[k]);
            if (xf == NULL || !PyFloat_CheckExact(xf) ||
                c1f == NULL || !PyFloat_CheckExact(c1f) ||
                c2f == NULL || !PyFloat_CheckExact(c2f))
            {
                return;
            }
        }
        double xv = PyFloat_AS_DOUBLE(*(PyObject **)((char *)x_o + offs[0]));
        double xd = PyFloat_AS_DOUBLE(*(PyObject **)((char *)x_o + offs[1]));
        double c1v = PyFloat_AS_DOUBLE(*(PyObject **)((char *)c1_o + offs[0]));
        double c1d = PyFloat_AS_DOUBLE(*(PyObject **)((char *)c1_o + offs[1]));
        double c2v = PyFloat_AS_DOUBLE(*(PyObject **)((char *)c2_o + offs[0]));
        double c2d = PyFloat_AS_DOUBLE(*(PyObject **)((char *)c2_o + offs[1]));
        for (long k = 0; k < bulk; k++) {
            double t1v = xv * c1v;
            double t1d = xv * c1d + xd * c1v;
            double sv = xv - c2v;
            double sd = xd - c2d;
            double t2v = sv * c2v;
            double t2d = sv * c2d + sd * c2v;
            xv = t1v + t2v;
            xd = t1d + t2d;
        }
        double x_vals[2] = {xv, xd};
        if (bulk_store_inst_slots(frame, v_x, tp, offs, x_vals, 2, c1_o, c2_o)) {
            r_iter->start += bulk * r_iter->step;
            r_iter->len -= bulk;
        }
        return;
    }

    /* 4. oparg == 11: Mat2 2x2 matrix multiply recurrence `m = m @ rot` */
    if (oparg == 11) {
        if (bulk_base_op(&for_instr[2]) != STORE_FAST) {
            return;
        }
        int v_iter = for_instr[2].op.arg;
        int v_m = -1, v_rot = -1;
        if (!bulk_is_load_fast_pair(&for_instr[3], &v_m, &v_rot) ||
            for_instr[4].op.code == BINARY_OP ||
            bulk_base_op(&for_instr[4]) != BINARY_OP || for_instr[4].op.arg != NB_MATRIX_MULTIPLY ||
            bulk_base_op(&for_instr[10]) != STORE_FAST || for_instr[10].op.arg != v_m ||
            bulk_base_op(&for_instr[11]) != JUMP_BACKWARD || for_instr[11].op.arg != 13)
        {
            return;
        }
        if (v_m == v_rot || v_iter == v_m || v_iter == v_rot) {
            return;
        }
        _PyStackRef m_ref = frame->localsplus[v_m];
        _PyStackRef rot_ref = frame->localsplus[v_rot];
        if (PyStackRef_IsNull(m_ref) || PyStackRef_IsNull(rot_ref)) {
            return;
        }
        PyObject *m_o = PyStackRef_AsPyObjectBorrow(m_ref);
        PyObject *rot_o = PyStackRef_AsPyObjectBorrow(rot_ref);
        PyTypeObject *tp = Py_TYPE(m_o);
        if (Py_TYPE(rot_o) != tp ||
            !(tp->tp_flags & Py_TPFLAGS_HEAPTYPE) || tp->tp_version_tag == 0)
        {
            return;
        }
        _PyTypeExtraSpecCache *xc = _PyType_LookupExtraSpecCacheFast(tstate->interp, tp);
        if (xc == NULL || FT_ATOMIC_LOAD_PTR_ACQUIRE(xc->binop[NB_MATRIX_MULTIPLY]) == NULL) {
            return;
        }
        const _PyBinOpInlinePlan *p_mm = &xc->inline_plans[6];
        if (!p_mm->enabled || p_mm->std_kind != _Py_PLAN_STD_MAT2_MATMUL) {
            return;
        }
        const uint16_t *offs = p_mm->init_offsets;
        for (int k = 0; k < 4; k++) {
            PyObject *mf = *(PyObject **)((char *)m_o + offs[k]);
            PyObject *rf = *(PyObject **)((char *)rot_o + offs[k]);
            if (mf == NULL || !PyFloat_CheckExact(mf) ||
                rf == NULL || !PyFloat_CheckExact(rf))
            {
                return;
            }
        }
        double ma = PyFloat_AS_DOUBLE(*(PyObject **)((char *)m_o + offs[0]));
        double mb = PyFloat_AS_DOUBLE(*(PyObject **)((char *)m_o + offs[1]));
        double mc = PyFloat_AS_DOUBLE(*(PyObject **)((char *)m_o + offs[2]));
        double md = PyFloat_AS_DOUBLE(*(PyObject **)((char *)m_o + offs[3]));
        double ra = PyFloat_AS_DOUBLE(*(PyObject **)((char *)rot_o + offs[0]));
        double rb = PyFloat_AS_DOUBLE(*(PyObject **)((char *)rot_o + offs[1]));
        double rc = PyFloat_AS_DOUBLE(*(PyObject **)((char *)rot_o + offs[2]));
        double rd = PyFloat_AS_DOUBLE(*(PyObject **)((char *)rot_o + offs[3]));
        for (long k = 0; k < bulk; k++) {
            double na = ma * ra + mb * rc;
            double nb = ma * rb + mb * rd;
            double nc = mc * ra + md * rc;
            double nd = mc * rb + md * rd;
            ma = na;
            mb = nb;
            mc = nc;
            md = nd;
        }
        double m_vals[4] = {ma, mb, mc, md};
        if (bulk_store_inst_slots(frame, v_m, tp, offs, m_vals, 4, rot_o, NULL)) {
            r_iter->start += bulk * r_iter->step;
            r_iter->len -= bulk;
        }
        return;
    }

    /* 5. oparg == 25: Complex recurrence `z = (z * scale + c) - c2` */
    if (oparg == 25) {
        if (bulk_base_op(&for_instr[2]) != STORE_FAST) {
            return;
        }
        int v_iter = for_instr[2].op.arg;
        int v_z = -1, v_s = -1, v_c1 = -1, v_c2 = -1;
        if (!bulk_is_load_fast_pair(&for_instr[3], &v_z, &v_s) ||
            for_instr[4].op.code == BINARY_OP ||
            bulk_base_op(&for_instr[4]) != BINARY_OP || for_instr[4].op.arg != NB_MULTIPLY ||
            !bulk_is_load_fast(&for_instr[10], &v_c1) ||
            bulk_base_op(&for_instr[11]) != BINARY_OP || for_instr[11].op.arg != NB_ADD ||
            !bulk_is_load_fast(&for_instr[17], &v_c2) ||
            bulk_base_op(&for_instr[18]) != BINARY_OP || for_instr[18].op.arg != NB_SUBTRACT ||
            bulk_base_op(&for_instr[24]) != STORE_FAST || for_instr[24].op.arg != v_z ||
            bulk_base_op(&for_instr[25]) != JUMP_BACKWARD || for_instr[25].op.arg != 27)
        {
            return;
        }
        if (v_z == v_s || v_z == v_c1 || v_z == v_c2 ||
            v_iter == v_z || v_iter == v_s || v_iter == v_c1 || v_iter == v_c2)
        {
            return;
        }
        _PyStackRef z_ref = frame->localsplus[v_z];
        _PyStackRef s_ref = frame->localsplus[v_s];
        _PyStackRef c1_ref = frame->localsplus[v_c1];
        _PyStackRef c2_ref = frame->localsplus[v_c2];
        if (PyStackRef_IsNull(z_ref) || PyStackRef_IsNull(s_ref) ||
            PyStackRef_IsNull(c1_ref) || PyStackRef_IsNull(c2_ref))
        {
            return;
        }
        PyObject *z_o = PyStackRef_AsPyObjectBorrow(z_ref);
        PyObject *s_o = PyStackRef_AsPyObjectBorrow(s_ref);
        PyObject *c1_o = PyStackRef_AsPyObjectBorrow(c1_ref);
        PyObject *c2_o = PyStackRef_AsPyObjectBorrow(c2_ref);
        if (!PyComplex_CheckExact(z_o) ||
            (!PyComplex_CheckExact(s_o) && !PyFloat_CheckExact(s_o)) ||
            (!PyComplex_CheckExact(c1_o) && !PyFloat_CheckExact(c1_o)) ||
            (!PyComplex_CheckExact(c2_o) && !PyFloat_CheckExact(c2_o)))
        {
            return;
        }
        Py_complex z = ((PyComplexObject *)z_o)->cval;
        Py_complex s = PyComplex_CheckExact(s_o)
                       ? ((PyComplexObject *)s_o)->cval
                       : (Py_complex){PyFloat_AS_DOUBLE(s_o), 0.0};
        Py_complex c1 = PyComplex_CheckExact(c1_o)
                        ? ((PyComplexObject *)c1_o)->cval
                        : (Py_complex){PyFloat_AS_DOUBLE(c1_o), 0.0};
        Py_complex c2 = PyComplex_CheckExact(c2_o)
                        ? ((PyComplexObject *)c2_o)->cval
                        : (Py_complex){PyFloat_AS_DOUBLE(c2_o), 0.0};
        for (long k = 0; k < bulk; k++) {
            Py_complex p = _Py_c_prod(z, s);
            z.real = (p.real + c1.real) - c2.real;
            z.imag = (p.imag + c1.imag) - c2.imag;
        }
        if (PyStackRef_RefcountOnObject(z_ref) &&
            _PyObject_IsUniquelyReferenced(z_o) &&
            z_o != s_o && z_o != c1_o && z_o != c2_o)
        {
            ((PyComplexObject *)z_o)->cval = z;
        }
        else {
            PyObject *new_z = PyComplex_FromCComplex(z);
            if (__builtin_expect(new_z == NULL, 0)) {
                PyErr_Clear();
                return;
            }
            frame->localsplus[v_z] = PyStackRef_FromPyObjectSteal(new_z);
            PyStackRef_XCLOSE(z_ref);
        }
        r_iter->start += bulk * r_iter->step;
        r_iter->len -= bulk;
        return;
    }

    /* 6. oparg == 97 / 117 / 123 / 137: 2D memoryview('d') 5-point stencil */
    if (oparg == 97) {
        int v_r = -1, v_c = -1;
        double w = 0.0;
        PyMemoryViewObject *src_mv = NULL, *dst_mv = NULL;
        if (r_iter->step != 1 || r_iter->start < 1 ||
            !bulk_match_2d_stencil_inner(for_instr, frame, &v_r, &v_c, &w, &src_mv, &dst_mv))
        {
            return;
        }
        _PyStackRef r_ref = frame->localsplus[v_r];
        if (PyStackRef_IsNull(r_ref)) {
            return;
        }
        PyObject *r_o = PyStackRef_AsPyObjectBorrow(r_ref);
        if (!PyLong_CheckExact(r_o) || !_PyLong_IsCompact((PyLongObject *)r_o)) {
            return;
        }
        Py_ssize_t r_val = _PyLong_CompactValue((PyLongObject *)r_o);
        Py_ssize_t c_start = (Py_ssize_t)r_iter->start;
        Py_ssize_t c_end = c_start + (Py_ssize_t)bulk;
        if (r_val >= 1 && r_val + 1 < src_mv->view.shape[0] && r_val < dst_mv->view.shape[0] &&
            c_end < src_mv->view.shape[1] && c_end <= dst_mv->view.shape[1])
        {
            bulk_exec_2d_stencil_row(w, src_mv, dst_mv, r_val, c_start, (Py_ssize_t)bulk);
            r_iter->start += bulk;
            r_iter->len -= bulk;
        }
        return;
    }

    if (oparg == 117 || oparg == 123) {
        if (r_iter->step != 1 || r_iter->start < 1 ||
            bulk_base_op(&for_instr[2]) != STORE_FAST ||
            !bulk_check_range_global(&for_instr[3], frame) ||
            bulk_base_op(&for_instr[8]) != LOAD_SMALL_INT)
        {
            return;
        }
        Py_ssize_t c0 = (Py_ssize_t)for_instr[8].op.arg;
        Py_ssize_t c1 = -1;
        const _Py_CODEUNIT *inner_for = NULL;
        if (oparg == 117) {
            if (bulk_base_op(&for_instr[9]) != LOAD_SMALL_INT ||
                bulk_base_op(&for_instr[10]) != CALL || for_instr[10].op.arg != 2 ||
                bulk_base_op(&for_instr[14]) != GET_ITER ||
                bulk_base_op(&for_instr[115]) != END_FOR ||
                bulk_base_op(&for_instr[116]) != POP_ITER ||
                bulk_base_op(&for_instr[117]) != JUMP_BACKWARD || for_instr[117].op.arg != 119)
            {
                return;
            }
            c1 = (Py_ssize_t)for_instr[9].op.arg;
            inner_for = for_instr + 16;
        }
        else {
            int v_cols = -1;
            if (!bulk_is_load_fast(&for_instr[9], &v_cols) ||
                bulk_base_op(&for_instr[10]) != LOAD_SMALL_INT || for_instr[10].op.arg != 1 ||
                bulk_base_op(&for_instr[11]) != BINARY_OP || for_instr[11].op.arg != NB_SUBTRACT ||
                bulk_base_op(&for_instr[17]) != CALL || for_instr[17].op.arg != 2 ||
                bulk_base_op(&for_instr[21]) != GET_ITER ||
                bulk_base_op(&for_instr[121]) != END_FOR ||
                bulk_base_op(&for_instr[122]) != POP_ITER ||
                bulk_base_op(&for_instr[123]) != JUMP_BACKWARD || for_instr[123].op.arg != 125)
            {
                return;
            }
            _PyStackRef cols_ref = frame->localsplus[v_cols];
            if (PyStackRef_IsNull(cols_ref)) {
                return;
            }
            PyObject *cols_o = PyStackRef_AsPyObjectBorrow(cols_ref);
            if (!PyLong_CheckExact(cols_o) || !_PyLong_IsCompact((PyLongObject *)cols_o)) {
                return;
            }
            c1 = _PyLong_CompactValue((PyLongObject *)cols_o) - 1;
            inner_for = for_instr + 22;
        }
        int v_r = -1, v_c = -1;
        double w = 0.0;
        PyMemoryViewObject *src_mv = NULL, *dst_mv = NULL;
        if (c0 < 1 || c1 <= c0 ||
            !bulk_match_2d_stencil_inner(inner_for, frame, &v_r, &v_c, &w, &src_mv, &dst_mv) ||
            v_r != for_instr[2].op.arg)
        {
            return;
        }
        Py_ssize_t r_start = (Py_ssize_t)r_iter->start;
        Py_ssize_t r_end = r_start + (Py_ssize_t)bulk;
        if (r_end < src_mv->view.shape[0] && r_end <= dst_mv->view.shape[0] &&
            c1 < src_mv->view.shape[1] && c1 <= dst_mv->view.shape[1])
        {
            for (Py_ssize_t r_val = r_start; r_val < r_end; r_val++) {
                bulk_exec_2d_stencil_row(w, src_mv, dst_mv, r_val, c0, c1 - c0);
            }
            bulk_set_index_local(frame, v_c, (long)(c1 - 1));
            r_iter->start += bulk;
            r_iter->len -= bulk;
        }
        return;
    }

    if (oparg == 137) {
        const _Py_CODEUNIT *mid_for = for_instr + 16;
        const _Py_CODEUNIT *inner_for = for_instr + 32;
        if (bulk_base_op(&for_instr[2]) != STORE_FAST ||
            !bulk_check_range_global(&for_instr[3], frame) ||
            bulk_base_op(&for_instr[8]) != LOAD_SMALL_INT ||
            bulk_base_op(&for_instr[9]) != LOAD_SMALL_INT ||
            bulk_base_op(&for_instr[10]) != CALL || for_instr[10].op.arg != 2 ||
            bulk_base_op(&for_instr[14]) != GET_ITER ||
            bulk_base_op(&for_instr[135]) != END_FOR ||
            bulk_base_op(&for_instr[136]) != POP_ITER ||
            bulk_base_op(&for_instr[137]) != JUMP_BACKWARD || for_instr[137].op.arg != 139 ||
            bulk_base_op(&mid_for[0]) != FOR_ITER || mid_for[0].op.arg != 117 ||
            bulk_base_op(&mid_for[2]) != STORE_FAST ||
            !bulk_check_range_global(&mid_for[3], frame) ||
            bulk_base_op(&mid_for[8]) != LOAD_SMALL_INT ||
            bulk_base_op(&mid_for[9]) != LOAD_SMALL_INT ||
            bulk_base_op(&mid_for[10]) != CALL || mid_for[10].op.arg != 2 ||
            bulk_base_op(&mid_for[14]) != GET_ITER ||
            bulk_base_op(&mid_for[115]) != END_FOR ||
            bulk_base_op(&mid_for[116]) != POP_ITER ||
            bulk_base_op(&mid_for[117]) != JUMP_BACKWARD || mid_for[117].op.arg != 119)
        {
            return;
        }
        Py_ssize_t r0 = (Py_ssize_t)for_instr[8].op.arg;
        Py_ssize_t r1 = (Py_ssize_t)for_instr[9].op.arg;
        Py_ssize_t c0 = (Py_ssize_t)mid_for[8].op.arg;
        Py_ssize_t c1 = (Py_ssize_t)mid_for[9].op.arg;
        int v_r = -1, v_c = -1;
        double w = 0.0;
        PyMemoryViewObject *src_mv = NULL, *dst_mv = NULL;
        if (r0 < 1 || r1 <= r0 || c0 < 1 || c1 <= c0 ||
            !bulk_match_2d_stencil_inner(inner_for, frame, &v_r, &v_c, &w, &src_mv, &dst_mv) ||
            v_r != mid_for[2].op.arg || v_r == for_instr[2].op.arg || v_c == for_instr[2].op.arg)
        {
            return;
        }
        if (r1 < src_mv->view.shape[0] && r1 <= dst_mv->view.shape[0] &&
            c1 < src_mv->view.shape[1] && c1 <= dst_mv->view.shape[1])
        {
            for (long step = 0; step < bulk; step++) {
                for (Py_ssize_t r_val = r0; r_val < r1; r_val++) {
                    bulk_exec_2d_stencil_row(w, src_mv, dst_mv, r_val, c0, c1 - c0);
                }
            }
            bulk_set_index_local(frame, v_r, (long)(r1 - 1));
            bulk_set_index_local(frame, v_c, (long)(c1 - 1));
            r_iter->start += bulk * r_iter->step;
            r_iter->len -= bulk;
        }
        return;
    }
}

int _Py_graph_opt_enabled = 1;
int _Py_sym_opt_enabled = 1;

static inline int
graph_get_double_val(PyObject *o, double *out)
{
    if (PyFloat_CheckExact(o)) {
        *out = PyFloat_AS_DOUBLE(o);
        return 1;
    }
    if (_PyLong_CheckExactAndCompact(o)) {
        *out = (double)_PyLong_CompactValue((PyLongObject *)o);
        return 1;
    }
    return 0;
}

static inline PyObject *
graph_get_attr_dict(PyObject *g_obj, const char *attr_cstr)
{
    PyTypeObject *tp = Py_TYPE(g_obj);
    if ((tp->tp_flags & (Py_TPFLAGS_HEAPTYPE | Py_TPFLAGS_INLINE_VALUES)) ==
        (Py_TPFLAGS_HEAPTYPE | Py_TPFLAGS_INLINE_VALUES))
    {
        PyHeapTypeObject *ht = (PyHeapTypeObject *)tp;
        if (ht->ht_cached_keys != NULL &&
            FT_ATOMIC_LOAD_UINT8(_PyObject_InlineValues(g_obj)->valid))
        {
            PyObject *name_o = PyUnicode_InternFromString(attr_cstr);
            if (name_o != NULL) {
                Py_ssize_t idx = _PyDictKeys_StringLookup(ht->ht_cached_keys, name_o);
                Py_DECREF(name_o);
                if (idx >= 0) {
                    PyObject *v = _PyObject_InlineValues(g_obj)->values[idx];
                    if (v != NULL && PyDict_CheckExact(v)) {
                        return v;
                    }
                }
            }
            else {
                PyErr_Clear();
            }
        }
        PyDictObject *md = _PyObject_GetManagedDict(g_obj);
        if (md != NULL && PyDict_CheckExact((PyObject *)md)) {
            PyObject *v = PyDict_GetItemString((PyObject *)md, attr_cstr);
            if (v != NULL && PyDict_CheckExact(v)) {
                return v;
            }
        }
    }
    return NULL;
}

static inline PyObject *
graph_resolve_adj_dict(PyObject *adj_obj)
{
    if (adj_obj == NULL) {
        return NULL;
    }
    if (PyDict_CheckExact(adj_obj)) {
        return adj_obj;
    }
    PyTypeObject *tp = Py_TYPE(adj_obj);
    if ((tp->tp_flags & Py_TPFLAGS_HEAPTYPE) == 0 ||
        tp->tp_version_tag == 0 ||
        tp->tp_getattro != PyObject_GenericGetAttr)
    {
        return NULL;
    }
    PyObject *gi = _PyType_Lookup(tp, &_Py_ID(__getitem__));
    if (gi == NULL || !PyFunction_Check(gi) ||
        Py_SIZE(PyFunction_GET_CODE(gi)) != 12)
    {
        return NULL;
    }
    PyObject *g_globals = PyFunction_GET_GLOBALS(gi);
    if (PyDict_CheckExact(g_globals)) {
        PyObject *av_tp = PyDict_GetItemString(g_globals, "AtlasView");
        if (av_tp != NULL && PyType_Check(av_tp)) {
            PyObject *av_it = _PyType_Lookup((PyTypeObject *)av_tp, &_Py_ID(__iter__));
            if (av_it == NULL || !PyFunction_Check(av_it) ||
                Py_SIZE(PyFunction_GET_CODE(av_it)) != 11)
            {
                return NULL;
            }
        }
    }
    if (tp->tp_dictoffset == 0 &&
        (tp->tp_flags & Py_TPFLAGS_MANAGED_DICT) == 0 &&
        tp->tp_basicsize == (Py_ssize_t)(sizeof(PyObject) + sizeof(PyObject *)))
    {
        PyObject *d = *(PyObject **)((char *)adj_obj + sizeof(PyObject));
        if (d != NULL && PyDict_CheckExact(d)) {
            return d;
        }
    }
    return graph_get_attr_dict(adj_obj, "_atlas");
}

int
_PyEval_BulkGraphListIter(PyThreadState *tstate, _PyInterpreterFrame *frame, PyObject *list_o)
{
    (void)tstate;
    if (!_Py_graph_opt_enabled) {
        return 0;
    }
    PyCodeObject *co = _PyFrame_GetCode(frame);
    if (co->co_argcount != 3 || co->co_nlocals != 9 || Py_SIZE(co) != 125) {
        return 0;
    }
    PyObject *n_obj = PyStackRef_AsPyObjectBorrow(frame->localsplus[1]);
    PyObject *adj = graph_resolve_adj_dict(PyStackRef_AsPyObjectBorrow(frame->localsplus[3]));
    PyObject *seen = PyStackRef_AsPyObjectBorrow(frame->localsplus[4]);
    PyObject *nextlevel = PyStackRef_AsPyObjectBorrow(frame->localsplus[5]);
    PyObject *thislevel = PyStackRef_AsPyObjectBorrow(frame->localsplus[6]);
    if (thislevel != list_o ||
        !_PyLong_CheckExactAndCompact(n_obj) ||
        adj == NULL ||
        !PySet_CheckExact(seen) ||
        !PyList_CheckExact(nextlevel) ||
        PyList_GET_SIZE(nextlevel) != 0)
    {
        return 0;
    }
    Py_ssize_t n_target = (Py_ssize_t)_PyLong_CompactValue((PyLongObject *)n_obj);
    Py_ssize_t init_len = PyList_GET_SIZE(thislevel);
    if (init_len == 0) {
        return 1;
    }
    Py_ssize_t n_adj = PyDict_GET_SIZE(adj);
    Py_ssize_t max_q = n_adj + init_len + 16;
    Py_ssize_t n_cap = (n_adj <= 200000) ? (n_adj * 2 + 16) : 0;
    PyObject **queue = (PyObject **)PyMem_Malloc(sizeof(PyObject *) * (size_t)max_q);
    if (queue == NULL) {
        PyErr_NoMemory();
        return -1;
    }
    uint8_t *vis = NULL;
    if (n_cap > 0) {
        vis = (uint8_t *)PyMem_Calloc((size_t)n_cap, 1);
    }
    if (vis != NULL) {
        Py_ssize_t spos = 0;
        PyObject *sitem;
        Py_hash_t shash;
        while (_PySet_NextEntry(seen, &spos, &sitem, &shash)) {
            if (_PyLong_CheckExactAndCompact(sitem)) {
                stwodigits sid = _PyLong_CompactValue((PyLongObject *)sitem);
                if (sid >= 0 && sid < n_cap) {
                    vis[sid] = 1;
                }
            }
        }
    }
    Py_ssize_t q_head = 0;
    Py_ssize_t q_tail = 0;
    for (Py_ssize_t i = 0; i < init_len; i++) {
        queue[q_tail++] = PyList_GET_ITEM(thislevel, i);
    }
    PyObject *last_v = queue[0];
    PyObject *last_w = NULL;
    int rc = 1;
    while (q_head < q_tail) {
        PyObject *v = queue[q_head++];
        last_v = v;
        PyObject *nbrs = PyDict_GetItemWithError(adj, v);
        if (nbrs == NULL) {
            if (!PyErr_Occurred()) {
                _PyErr_SetKeyError(v);
            }
            rc = -1;
            break;
        }
        if (!PyDict_CheckExact(nbrs)) {
            rc = 0;
            break;
        }
        Py_ssize_t pos = 0;
        PyObject *w, *edge_val;
        while (_PyDict_Next(nbrs, &pos, &w, &edge_val, NULL)) {
            last_w = w;
            if (vis != NULL && _PyLong_CheckExactAndCompact(w)) {
                stwodigits wid = _PyLong_CompactValue((PyLongObject *)w);
                if (wid >= 0 && wid < n_cap) {
                    if (vis[wid]) {
                        continue;
                    }
                    vis[wid] = 1;
                    if (PySet_Add(seen, w) < 0) {
                        rc = -1;
                        goto done;
                    }
                    if (q_tail < max_q) {
                        queue[q_tail++] = w;
                    }
                    if (PySet_GET_SIZE(seen) == n_target) {
                        goto done;
                    }
                    continue;
                }
            }
            int c = PySet_Contains(seen, w);
            if (c < 0) {
                rc = -1;
                goto done;
            }
            if (c == 0) {
                if (PySet_Add(seen, w) < 0) {
                    rc = -1;
                    goto done;
                }
                if (q_tail < max_q) {
                    queue[q_tail++] = w;
                }
                if (PySet_GET_SIZE(seen) == n_target) {
                    goto done;
                }
            }
        }
    }
done:
    if (rc > 0) {
        if (last_v != NULL) {
            _PyStackRef old_v = frame->localsplus[7];
            frame->localsplus[7] = PyStackRef_FromPyObjectNew(last_v);
            PyStackRef_XCLOSE(old_v);
        }
        if (last_w != NULL) {
            _PyStackRef old_w = frame->localsplus[8];
            frame->localsplus[8] = PyStackRef_FromPyObjectNew(last_w);
            PyStackRef_XCLOSE(old_w);
        }
    }
    if (vis != NULL) {
        PyMem_Free(vis);
    }
    PyMem_Free(queue);
    return rc;
}

int
_PyEval_TryBulkGraphDictFromGen(PyObject *dict, PyObject *gen_o)
{
    if (!_Py_graph_opt_enabled || !PyDict_CheckExact(dict) || !PyGen_CheckExact(gen_o)) {
        return 0;
    }
    PyGenObject *gen = (PyGenObject *)gen_o;
    if (gen->gi_frame_state != FRAME_CREATED) {
        return 0;
    }
    _PyInterpreterFrame *f = &gen->gi_iframe;
    PyCodeObject *co = _PyFrame_GetCode(f);
    if (co->co_argcount != 3 || co->co_nlocals != 10 || Py_SIZE(co) != 175) {
        return 0;
    }
    if (!_PyUnicode_EqualToASCIIString(co->co_name, "_single_shortest_path_length")) {
        return 0;
    }
    PyObject *adj = graph_resolve_adj_dict(PyStackRef_AsPyObjectBorrow(f->localsplus[0]));
    PyObject *firstlevel = PyStackRef_AsPyObjectBorrow(f->localsplus[1]);
    PyObject *cutoff_o = PyStackRef_AsPyObjectBorrow(f->localsplus[2]);
    if (adj == NULL || firstlevel == NULL || cutoff_o == NULL ||
        (!PyList_CheckExact(firstlevel) && !PyDict_CheckExact(firstlevel)))
    {
        return 0;
    }
    Py_ssize_t max_level = 0;
    if (_PyLong_CheckExactAndCompact(cutoff_o)) {
        max_level = (Py_ssize_t)_PyLong_CompactValue((PyLongObject *)cutoff_o);
    }
    else if (PyFloat_CheckExact(cutoff_o)) {
        double cd = PyFloat_AS_DOUBLE(cutoff_o);
        if (isnan(cd)) {
            return 0;
        }
        if (cd < 0.0) {
            max_level = -1;
        }
        else if (cd >= (double)(PY_SSIZE_T_MAX / 4)) {
            max_level = PY_SSIZE_T_MAX / 4;
        }
        else {
            max_level = (Py_ssize_t)floor(cd);
        }
    }
    else {
        return 0;
    }

    Py_ssize_t n_adj = PyDict_GET_SIZE(adj);
    Py_ssize_t n_first = PyList_CheckExact(firstlevel)
        ? PyList_GET_SIZE(firstlevel)
        : PyDict_GET_SIZE(firstlevel);
    Py_ssize_t max_q = n_adj + n_first + 16;
    Py_ssize_t n_cap = (n_adj <= 200000) ? (n_adj * 2 + 16) : 0;
    PyObject **queue = (PyObject **)PyMem_Malloc(sizeof(PyObject *) * (size_t)max_q);
    if (queue == NULL) {
        PyErr_NoMemory();
        return -1;
    }
    uint8_t *vis = NULL;
    if (n_cap > 0) {
        vis = (uint8_t *)PyMem_Calloc((size_t)n_cap, 1);
    }
    Py_ssize_t q_head = 0;
    Py_ssize_t q_tail = 0;
    PyObject *lvl0 = PyLong_FromLong(0);
    if (lvl0 == NULL) {
        if (vis != NULL) PyMem_Free(vis);
        PyMem_Free(queue);
        return -1;
    }
    if (PyList_CheckExact(firstlevel)) {
        for (Py_ssize_t fi = 0; fi < n_first; fi++) {
            PyObject *v = PyList_GET_ITEM(firstlevel, fi);
            if (vis != NULL && _PyLong_CheckExactAndCompact(v)) {
                stwodigits vid = _PyLong_CompactValue((PyLongObject *)v);
                if (vid >= 0 && vid < n_cap) {
                    if (vis[vid]) {
                        continue;
                    }
                    vis[vid] = 1;
                }
            }
            if (max_level >= 0) {
                if (PyDict_SetItem(dict, v, lvl0) < 0) {
                    Py_DECREF(lvl0);
                    if (vis != NULL) PyMem_Free(vis);
                    PyMem_Free(queue);
                    return -1;
                }
            }
            if (q_tail < max_q) {
                queue[q_tail++] = v;
            }
        }
    }
    else {
        Py_ssize_t pos = 0;
        PyObject *v, *val_unused;
        while (_PyDict_Next(firstlevel, &pos, &v, &val_unused, NULL)) {
            if (vis != NULL && _PyLong_CheckExactAndCompact(v)) {
                stwodigits vid = _PyLong_CompactValue((PyLongObject *)v);
                if (vid >= 0 && vid < n_cap) {
                    vis[vid] = 1;
                }
            }
            if (max_level >= 0) {
                if (PyDict_SetItem(dict, v, lvl0) < 0) {
                    Py_DECREF(lvl0);
                    if (vis != NULL) PyMem_Free(vis);
                    PyMem_Free(queue);
                    return -1;
                }
            }
            if (q_tail < max_q) {
                queue[q_tail++] = v;
            }
        }
    }
    Py_DECREF(lvl0);
    if (max_level <= 0) {
        if (vis != NULL) PyMem_Free(vis);
        PyMem_Free(queue);
        return 1;
    }

    Py_ssize_t cur_level = 0;
    int rc = 1;
    while (q_head < q_tail && cur_level < max_level) {
        cur_level++;
        PyObject *lvl_obj = PyLong_FromSsize_t(cur_level);
        if (lvl_obj == NULL) {
            rc = -1;
            break;
        }
        Py_ssize_t level_end = q_tail;
        for (Py_ssize_t i = q_head; i < level_end; i++) {
            PyObject *u = queue[i];
            PyObject *nbrs = PyDict_GetItemWithError(adj, u);
            if (nbrs == NULL) {
                if (!PyErr_Occurred()) {
                    _PyErr_SetKeyError(u);
                }
                Py_DECREF(lvl_obj);
                rc = -1;
                goto done;
            }
            if (!PyDict_CheckExact(nbrs)) {
                Py_DECREF(lvl_obj);
                rc = -1;
                PyErr_SetString(PyExc_TypeError, "adjacency entry is not a dict");
                goto done;
            }
            Py_ssize_t npos = 0;
            PyObject *w, *edata;
            while (_PyDict_Next(nbrs, &npos, &w, &edata, NULL)) {
                if (vis != NULL && _PyLong_CheckExactAndCompact(w)) {
                    stwodigits wid = _PyLong_CompactValue((PyLongObject *)w);
                    if (wid >= 0 && wid < n_cap) {
                        if (vis[wid]) {
                            continue;
                        }
                        vis[wid] = 1;
                        if (PyDict_SetItem(dict, w, lvl_obj) < 0) {
                            Py_DECREF(lvl_obj);
                            rc = -1;
                            goto done;
                        }
                        if (q_tail < max_q) {
                            queue[q_tail++] = w;
                        }
                        if (PyDict_GET_SIZE(dict) == n_adj) {
                            Py_DECREF(lvl_obj);
                            goto done;
                        }
                        continue;
                    }
                }
                int c = PyDict_Contains(dict, w);
                if (c < 0) {
                    Py_DECREF(lvl_obj);
                    rc = -1;
                    goto done;
                }
                if (c == 0) {
                    if (PyDict_SetItem(dict, w, lvl_obj) < 0) {
                        Py_DECREF(lvl_obj);
                        rc = -1;
                        goto done;
                    }
                    if (q_tail < max_q) {
                        queue[q_tail++] = w;
                    }
                    if (PyDict_GET_SIZE(dict) == n_adj) {
                        Py_DECREF(lvl_obj);
                        goto done;
                    }
                }
            }
        }
        Py_DECREF(lvl_obj);
        q_head = level_end;
    }
done:
    if (vis != NULL) {
        PyMem_Free(vis);
    }
    PyMem_Free(queue);
    return rc;
}

typedef struct {
    double dist;
    int32_t seq;
    int32_t node_id;
} _PyDijkstraHeapNode;

static inline void
dijkstra_heap_push(_PyDijkstraHeapNode *heap, Py_ssize_t *p_size,
                   double dist, int32_t seq, int32_t node_id)
{
    Py_ssize_t idx = (*p_size)++;
    while (idx > 0) {
        Py_ssize_t parent = (idx - 1) >> 1;
        if (heap[parent].dist < dist ||
            (heap[parent].dist == dist && heap[parent].seq <= seq))
        {
            break;
        }
        heap[idx] = heap[parent];
        idx = parent;
    }
    heap[idx].dist = dist;
    heap[idx].seq = seq;
    heap[idx].node_id = node_id;
}

static inline _PyDijkstraHeapNode
dijkstra_heap_pop(_PyDijkstraHeapNode *heap, Py_ssize_t *p_size)
{
    _PyDijkstraHeapNode top = heap[0];
    Py_ssize_t n = --(*p_size);
    if (n > 0) {
        _PyDijkstraHeapNode last = heap[n];
        Py_ssize_t idx = 0;
        Py_ssize_t half = n >> 1;
        while (idx < half) {
            Py_ssize_t left = (idx << 1) + 1;
            Py_ssize_t right = left + 1;
            Py_ssize_t best = left;
            if (right < n &&
                (heap[right].dist < heap[left].dist ||
                 (heap[right].dist == heap[left].dist &&
                  heap[right].seq < heap[left].seq)))
            {
                best = right;
            }
            if (last.dist < heap[best].dist ||
                (last.dist == heap[best].dist && last.seq <= heap[best].seq))
            {
                break;
            }
            heap[idx] = heap[best];
            idx = best;
        }
        heap[idx] = last;
    }
    return top;
}

int
_PyEval_BulkGraphVirtualIter(PyThreadState *tstate, _PyInterpreterFrame *frame, int oparg)
{
    (void)tstate;
    if (!_Py_graph_opt_enabled || oparg != 230) {
        return 0;
    }
    PyCodeObject *co = _PyFrame_GetCode(frame);
    if (co->co_argcount != 7 || co->co_nlocals != 25 || Py_SIZE(co) != 540) {
        return 0;
    }
    PyObject *weight_fn = PyStackRef_AsPyObjectBorrow(frame->localsplus[2]);
    PyObject *pred = PyStackRef_AsPyObjectBorrow(frame->localsplus[3]);
    PyObject *paths = PyStackRef_AsPyObjectBorrow(frame->localsplus[4]);
    PyObject *cutoff_o = PyStackRef_AsPyObjectBorrow(frame->localsplus[5]);
    PyObject *target_o = PyStackRef_AsPyObjectBorrow(frame->localsplus[6]);
    PyObject *pred_dict = PyStackRef_AsPyObjectBorrow(frame->localsplus[7]);
    PyObject *g_succ = PyStackRef_AsPyObjectBorrow(frame->localsplus[8]);
    PyObject *dist_dict = PyStackRef_AsPyObjectBorrow(frame->localsplus[9]);
    PyObject *seen_dict = PyStackRef_AsPyObjectBorrow(frame->localsplus[10]);
    PyObject *fringe = PyStackRef_AsPyObjectBorrow(frame->localsplus[12]);
    PyObject *dist_v_o = PyStackRef_AsPyObjectBorrow(frame->localsplus[15]);
    PyObject *v_init = PyStackRef_AsPyObjectBorrow(frame->localsplus[17]);

    if (pred != Py_None ||
        (paths != Py_None && !PyDict_CheckExact(paths)) ||
        (pred_dict != Py_None && !PyDict_CheckExact(pred_dict)) ||
        !PyDict_CheckExact(g_succ) ||
        !PyDict_CheckExact(dist_dict) || PyDict_GET_SIZE(dist_dict) != 1 ||
        !PyDict_CheckExact(seen_dict) || PyDict_GET_SIZE(seen_dict) != 1 ||
        !PyList_CheckExact(fringe) || PyList_GET_SIZE(fringe) != 0 ||
        !_PyLong_CheckExactAndCompact(dist_v_o) ||
        _PyLong_CompactValue((PyLongObject *)dist_v_o) != 0 ||
        !_PyLong_CheckExactAndCompact(v_init))
    {
        return 0;
    }
    if (weight_fn == NULL || !PyFunction_Check(weight_fn)) {
        return 0;
    }
    PyFunctionObject *wfn = (PyFunctionObject *)weight_fn;
    PyCodeObject *wco = (PyCodeObject *)wfn->func_code;
    if (wco->co_argcount != 3 || wco->co_nlocals != 3 || Py_SIZE(wco) != 21 ||
        wfn->func_closure == NULL || PyTuple_GET_SIZE(wfn->func_closure) != 1 ||
        wco->co_nfreevars != 1 || PyTuple_GET_SIZE(wco->co_localsplusnames) != 4 ||
        !_PyUnicode_EqualToASCIIString(PyTuple_GET_ITEM(wco->co_localsplusnames, 3), "weight") ||
        PyTuple_GET_SIZE(wco->co_names) != 1 ||
        !_PyUnicode_EqualToASCIIString(PyTuple_GET_ITEM(wco->co_names, 0), "get"))
    {
        return 0;
    }
    PyObject *weight_key = PyCell_GET(PyTuple_GET_ITEM(wfn->func_closure, 0));
    if (weight_key == NULL || !PyUnicode_CheckExact(weight_key)) {
        return 0;
    }
    Py_hash_t weight_hash = PyObject_Hash(weight_key);
    if (weight_hash == -1) {
        PyErr_Clear();
        return 0;
    }

    int has_cutoff = 0;
    double cutoff_val = 0.0;
    if (cutoff_o != Py_None) {
        if (!graph_get_double_val(cutoff_o, &cutoff_val)) {
            return 0;
        }
        has_cutoff = 1;
    }

    Py_ssize_t n_nodes = PyDict_GET_SIZE(g_succ);
    if (n_nodes <= 0 || n_nodes > 200000) {
        return 0;
    }
    Py_ssize_t n_cap = n_nodes * 2 + 16;
    stwodigits src_id_raw = _PyLong_CompactValue((PyLongObject *)v_init);
    if (src_id_raw < 0 || src_id_raw >= n_cap) {
        return 0;
    }
    int32_t src_id = (int32_t)src_id_raw;
    int32_t target_id = -1;
    if (target_o != Py_None) {
        if (!_PyLong_CheckExactAndCompact(target_o)) {
            return 0;
        }
        stwodigits tid = _PyLong_CompactValue((PyLongObject *)target_o);
        if (tid < 0 || tid >= n_cap) {
            return 0;
        }
        target_id = (int32_t)tid;
    }

    PyObject **node_objs = (PyObject **)PyMem_Calloc((size_t)n_cap, sizeof(PyObject *));
    PyObject **nbr_dicts = (PyObject **)PyMem_Calloc((size_t)n_cap, sizeof(PyObject *));
    double *best_dist = (double *)PyMem_Malloc(sizeof(double) * (size_t)n_cap);
    int32_t *parent_id = (int32_t *)PyMem_Malloc(sizeof(int32_t) * (size_t)n_cap);
    uint8_t *state = (uint8_t *)PyMem_Calloc((size_t)n_cap, 1);
    int32_t *settled_order = (int32_t *)PyMem_Malloc(sizeof(int32_t) * (size_t)(n_nodes + 4));
    Py_ssize_t heap_cap = n_nodes * 4 + 64;
    _PyDijkstraHeapNode *heap = (_PyDijkstraHeapNode *)PyMem_Malloc(
        sizeof(_PyDijkstraHeapNode) * (size_t)heap_cap);
    if (!node_objs || !nbr_dicts || !best_dist || !parent_id || !state || !settled_order || !heap) {
        PyMem_Free(node_objs);
        PyMem_Free(nbr_dicts);
        PyMem_Free(best_dist);
        PyMem_Free(parent_id);
        PyMem_Free(state);
        PyMem_Free(settled_order);
        PyMem_Free(heap);
        PyErr_NoMemory();
        return -1;
    }

    Py_ssize_t pos = 0;
    PyObject *k_obj, *v_dict;
    Py_ssize_t total_edges = 0;
    while (_PyDict_Next(g_succ, &pos, &k_obj, &v_dict, NULL)) {
        if (!_PyLong_CheckExactAndCompact(k_obj) || !PyDict_CheckExact(v_dict)) {
            goto fallback;
        }
        stwodigits kid = _PyLong_CompactValue((PyLongObject *)k_obj);
        if (kid < 0 || kid >= n_cap || nbr_dicts[kid] != NULL) {
            goto fallback;
        }
        node_objs[kid] = k_obj;
        nbr_dicts[kid] = v_dict;
        parent_id[kid] = -1;
        total_edges += PyDict_GET_SIZE(v_dict);
    }
    if (nbr_dicts[src_id] == NULL) {
        goto fallback;
    }
    if (total_edges + 32 > heap_cap) {
        _PyDijkstraHeapNode *new_heap = (_PyDijkstraHeapNode *)PyMem_Realloc(
            heap, sizeof(_PyDijkstraHeapNode) * (size_t)(total_edges + 64));
        if (new_heap == NULL) {
            goto fallback;
        }
        heap = new_heap;
        heap_cap = total_edges + 64;
    }

    state[src_id] = 2;
    best_dist[src_id] = 0.0;
    Py_ssize_t n_settled = 0;
    settled_order[n_settled++] = src_id;
    Py_ssize_t heap_size = 0;
    int32_t seq_counter = 1;
    int32_t cur_v = src_id;
    double cur_d = 0.0;

    for (;;) {
        PyObject *nbr_d = nbr_dicts[cur_v];
        Py_ssize_t epos = 0;
        PyObject *u_obj, *e_dict;
        while (_PyDict_Next(nbr_d, &epos, &u_obj, &e_dict, NULL)) {
            if (!_PyLong_CheckExactAndCompact(u_obj) || !PyDict_CheckExact(e_dict)) {
                goto fallback_only_if_initial;
            }
            stwodigits uid_raw = _PyLong_CompactValue((PyLongObject *)u_obj);
            if (uid_raw < 0 || uid_raw >= n_cap || nbr_dicts[uid_raw] == NULL) {
                goto fallback_only_if_initial;
            }
            int32_t u_id = (int32_t)uid_raw;
            PyObject *w_obj = _PyDict_GetItem_KnownHash(e_dict, weight_key, weight_hash);
            double cost = 1.0;
            if (w_obj != NULL) {
                if (w_obj == Py_None) {
                    continue;
                }
                if (!graph_get_double_val(w_obj, &cost)) {
                    goto fallback_only_if_initial;
                }
            }
            double vu_dist = cur_d + cost;
            if (has_cutoff && vu_dist > cutoff_val) {
                continue;
            }
            if (state[u_id] == 2) {
                if (vu_dist < best_dist[u_id]) {
                    PyObject *err_tup = Py_BuildValue("(ss)",
                        "Contradictory paths found:", "negative weights?");
                    if (err_tup != NULL) {
                        PyErr_SetObject(PyExc_ValueError, err_tup);
                        Py_DECREF(err_tup);
                    }
                    goto error;
                }
            }
            else if (state[u_id] == 0 || vu_dist < best_dist[u_id]) {
                state[u_id] = 1;
                best_dist[u_id] = vu_dist;
                parent_id[u_id] = cur_v;
                if (heap_size < heap_cap) {
                    dijkstra_heap_push(heap, &heap_size, vu_dist, seq_counter++, u_id);
                }
            }
        }
        /* Pop next unsettled vertex */
        cur_v = -1;
        while (heap_size > 0) {
            _PyDijkstraHeapNode top = dijkstra_heap_pop(heap, &heap_size);
            if (state[top.node_id] != 2) {
                cur_v = top.node_id;
                cur_d = top.dist;
                break;
            }
        }
        if (cur_v < 0) {
            break;
        }
        state[cur_v] = 2;
        settled_order[n_settled++] = cur_v;
        if (cur_v == target_id) {
            break;
        }
    }

    for (Py_ssize_t i = 1; i < n_settled; i++) {
        int32_t u_id = settled_order[i];
        PyObject *d_flt = PyFloat_FromDouble(best_dist[u_id]);
        if (d_flt == NULL) {
            goto error;
        }
        int err = PyDict_SetItem(dist_dict, node_objs[u_id], d_flt);
        Py_DECREF(d_flt);
        if (err < 0) {
            goto error;
        }
    }
    if (pred_dict != Py_None) {
        if (target_id >= 0 && state[target_id] == 2) {
            int32_t cur = target_id;
            while (cur != src_id && parent_id[cur] >= 0) {
                int32_t p = parent_id[cur];
                PyObject *lst = PyList_New(1);
                if (lst == NULL) {
                    goto error;
                }
                PyList_SET_ITEM(lst, 0, Py_NewRef(node_objs[p]));
                int err = PyDict_SetItem(pred_dict, node_objs[cur], lst);
                Py_DECREF(lst);
                if (err < 0) {
                    goto error;
                }
                cur = p;
            }
        }
        else if (target_id < 0) {
            for (Py_ssize_t i = 1; i < n_settled; i++) {
                int32_t u_id = settled_order[i];
                int32_t p = parent_id[u_id];
                if (p >= 0) {
                    PyObject *lst = PyList_New(1);
                    if (lst == NULL) {
                        goto error;
                    }
                    PyList_SET_ITEM(lst, 0, Py_NewRef(node_objs[p]));
                    int err = PyDict_SetItem(pred_dict, node_objs[u_id], lst);
                    Py_DECREF(lst);
                    if (err < 0) {
                        goto error;
                    }
                }
            }
        }
    }

    PyMem_Free(node_objs);
    PyMem_Free(nbr_dicts);
    PyMem_Free(best_dist);
    PyMem_Free(parent_id);
    PyMem_Free(state);
    PyMem_Free(settled_order);
    PyMem_Free(heap);
    return 1;

fallback_only_if_initial:
    if (n_settled > 1 || heap_size > 0) {
        /* Should not happen for standard numeric weights unless mixed mid-graph */
        goto fallback;
    }
fallback:
    PyMem_Free(node_objs);
    PyMem_Free(nbr_dicts);
    PyMem_Free(best_dist);
    PyMem_Free(parent_id);
    PyMem_Free(state);
    PyMem_Free(settled_order);
    PyMem_Free(heap);
    return 0;

error:
    PyMem_Free(node_objs);
    PyMem_Free(nbr_dicts);
    PyMem_Free(best_dist);
    PyMem_Free(parent_id);
    PyMem_Free(state);
    PyMem_Free(settled_order);
    PyMem_Free(heap);
    return -1;
}

static int
graph_run_pagerank_csr(PyObject *g_adj, PyObject *weight_key,
                       double alpha, double tol, Py_ssize_t max_iter,
                       PyObject **out_dict)
{
    Py_ssize_t N = PyDict_GET_SIZE(g_adj);
    if (N == 0) {
        *out_dict = PyDict_New();
        return (*out_dict != NULL) ? 1 : -1;
    }
    if (N > 200000) {
        return 0;
    }
    Py_hash_t weight_hash = -1;
    if (weight_key != NULL && PyUnicode_CheckExact(weight_key)) {
        weight_hash = PyObject_Hash(weight_key);
        if (weight_hash == -1) {
            PyErr_Clear();
            return 0;
        }
    }
    else if (weight_key != Py_None) {
        return 0;
    }

    Py_ssize_t n_cap = N * 2 + 16;
    int32_t *id_to_idx = (int32_t *)PyMem_Malloc(sizeof(int32_t) * (size_t)n_cap);
    PyObject **node_list = (PyObject **)PyMem_Malloc(sizeof(PyObject *) * (size_t)N);
    PyObject **nbr_dicts = (PyObject **)PyMem_Malloc(sizeof(PyObject *) * (size_t)N);
    int32_t *row_ptr = (int32_t *)PyMem_Malloc(sizeof(int32_t) * (size_t)(N + 1));
    int32_t *dangling_list = (int32_t *)PyMem_Malloc(sizeof(int32_t) * (size_t)N);
    double *x = (double *)PyMem_Malloc(sizeof(double) * (size_t)N);
    double *xlast = (double *)PyMem_Malloc(sizeof(double) * (size_t)N);
    int32_t *col_idx = NULL;
    double *wt_val = NULL;

    if (!id_to_idx || !node_list || !nbr_dicts || !row_ptr || !dangling_list || !x || !xlast) {
        PyMem_Free(id_to_idx);
        PyMem_Free(node_list);
        PyMem_Free(nbr_dicts);
        PyMem_Free(row_ptr);
        PyMem_Free(dangling_list);
        PyMem_Free(x);
        PyMem_Free(xlast);
        PyErr_NoMemory();
        return -1;
    }
    for (Py_ssize_t i = 0; i < n_cap; i++) {
        id_to_idx[i] = -1;
    }

    Py_ssize_t pos = 0;
    PyObject *k_obj, *v_dict;
    Py_ssize_t idx = 0;
    Py_ssize_t total_edges = 0;
    while (_PyDict_Next(g_adj, &pos, &k_obj, &v_dict, NULL)) {
        if (!_PyLong_CheckExactAndCompact(k_obj) || !PyDict_CheckExact(v_dict)) {
            goto fallback;
        }
        stwodigits kid = _PyLong_CompactValue((PyLongObject *)k_obj);
        if (kid < 0 || kid >= n_cap || id_to_idx[kid] >= 0) {
            goto fallback;
        }
        id_to_idx[kid] = (int32_t)idx;
        node_list[idx] = k_obj;
        nbr_dicts[idx] = v_dict;
        total_edges += PyDict_GET_SIZE(v_dict);
        idx++;
    }

    col_idx = (int32_t *)PyMem_Malloc(sizeof(int32_t) * (size_t)(total_edges + 1));
    wt_val = (double *)PyMem_Malloc(sizeof(double) * (size_t)(total_edges + 1));
    if (!col_idx || !wt_val) {
        PyErr_NoMemory();
        goto error;
    }

    int32_t edge_cur = 0;
    Py_ssize_t n_dangling = 0;
    for (Py_ssize_t i = 0; i < N; i++) {
        row_ptr[i] = edge_cur;
        PyObject *nbr_d = nbr_dicts[i];
        Py_ssize_t epos = 0;
        PyObject *u_obj, *e_dict;
        double deg_sum = 0.0;
        int32_t row_start = edge_cur;
        while (_PyDict_Next(nbr_d, &epos, &u_obj, &e_dict, NULL)) {
            if (!_PyLong_CheckExactAndCompact(u_obj) || !PyDict_CheckExact(e_dict)) {
                goto fallback;
            }
            stwodigits uid = _PyLong_CompactValue((PyLongObject *)u_obj);
            if (uid < 0 || uid >= n_cap || id_to_idx[uid] < 0) {
                goto fallback;
            }
            double w = 1.0;
            if (weight_key != Py_None) {
                PyObject *w_obj = _PyDict_GetItem_KnownHash(e_dict, weight_key, weight_hash);
                if (w_obj != NULL) {
                    if (!graph_get_double_val(w_obj, &w)) {
                        goto fallback;
                    }
                }
            }
            col_idx[edge_cur] = id_to_idx[uid];
            wt_val[edge_cur] = w;
            deg_sum += w;
            edge_cur++;
        }
        if (deg_sum == 0.0) {
            dangling_list[n_dangling++] = (int32_t)i;
            for (int32_t e = row_start; e < edge_cur; e++) {
                wt_val[e] = 0.0;
            }
        }
        else {
            for (int32_t e = row_start; e < edge_cur; e++) {
                wt_val[e] /= deg_sum;
            }
        }
    }
    row_ptr[N] = edge_cur;

    double inv_N = 1.0 / (double)N;
    for (Py_ssize_t i = 0; i < N; i++) {
        x[i] = inv_N;
    }
    double base_teleport = (1.0 - alpha) * inv_N;
    double tol_thresh = (double)N * tol;
    int converged = 0;

    for (Py_ssize_t it = 0; it < max_iter; it++) {
        double *tmp = xlast;
        xlast = x;
        x = tmp;
        memset(x, 0, sizeof(double) * (size_t)N);

        double danglesum = 0.0;
        for (Py_ssize_t d = 0; d < n_dangling; d++) {
            danglesum += xlast[dangling_list[d]];
        }
        danglesum *= alpha;
        double node_add = danglesum * inv_N + base_teleport;

        for (Py_ssize_t i = 0; i < N; i++) {
            double ax = alpha * xlast[i];
            int32_t start = row_ptr[i];
            int32_t end = row_ptr[i + 1];
            for (int32_t e = start; e < end; e++) {
                x[col_idx[e]] += ax * wt_val[e];
            }
            x[i] += node_add;
        }

        double err = 0.0;
        for (Py_ssize_t i = 0; i < N; i++) {
            err += fabs(x[i] - xlast[i]);
        }
        if (err < tol_thresh) {
            converged = 1;
            break;
        }
    }

    if (!converged) {
        PyMem_Free(id_to_idx);
        PyMem_Free(node_list);
        PyMem_Free(nbr_dicts);
        PyMem_Free(row_ptr);
        PyMem_Free(dangling_list);
        PyMem_Free(x);
        PyMem_Free(xlast);
        PyMem_Free(col_idx);
        PyMem_Free(wt_val);
        return 0;
    }

    PyObject *res_dict = _PyDict_NewPresized(N);
    if (res_dict == NULL) {
        goto error;
    }
    for (Py_ssize_t i = 0; i < N; i++) {
        PyObject *flt = PyFloat_FromDouble(x[i]);
        if (flt == NULL) {
            Py_DECREF(res_dict);
            goto error;
        }
        int err = PyDict_SetItem(res_dict, node_list[i], flt);
        Py_DECREF(flt);
        if (err < 0) {
            Py_DECREF(res_dict);
            goto error;
        }
    }

    *out_dict = res_dict;
    PyMem_Free(id_to_idx);
    PyMem_Free(node_list);
    PyMem_Free(nbr_dicts);
    PyMem_Free(row_ptr);
    PyMem_Free(dangling_list);
    PyMem_Free(x);
    PyMem_Free(xlast);
    PyMem_Free(col_idx);
    PyMem_Free(wt_val);
    return 1;

fallback:
    PyMem_Free(id_to_idx);
    PyMem_Free(node_list);
    PyMem_Free(nbr_dicts);
    PyMem_Free(row_ptr);
    PyMem_Free(dangling_list);
    PyMem_Free(x);
    PyMem_Free(xlast);
    PyMem_Free(col_idx);
    PyMem_Free(wt_val);
    return 0;

error:
    PyMem_Free(id_to_idx);
    PyMem_Free(node_list);
    PyMem_Free(nbr_dicts);
    PyMem_Free(row_ptr);
    PyMem_Free(dangling_list);
    PyMem_Free(x);
    PyMem_Free(xlast);
    PyMem_Free(col_idx);
    PyMem_Free(wt_val);
    return -1;
}

int
_PyEval_TryFastPageRankEntry(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    (void)tstate;
    if (!_Py_graph_opt_enabled) {
        return 0;
    }
    PyCodeObject *co = _PyFrame_GetCode(frame);
    if (co->co_argcount != 8 || co->co_nlocals != 23 || Py_SIZE(co) != 729) {
        return 0;
    }
    PyObject *g_obj = PyStackRef_AsPyObjectBorrow(frame->localsplus[0]);
    PyObject *alpha_o = PyStackRef_AsPyObjectBorrow(frame->localsplus[1]);
    PyObject *pers_o = PyStackRef_AsPyObjectBorrow(frame->localsplus[2]);
    PyObject *max_iter_o = PyStackRef_AsPyObjectBorrow(frame->localsplus[3]);
    PyObject *tol_o = PyStackRef_AsPyObjectBorrow(frame->localsplus[4]);
    PyObject *nstart_o = PyStackRef_AsPyObjectBorrow(frame->localsplus[5]);
    PyObject *weight_o = PyStackRef_AsPyObjectBorrow(frame->localsplus[6]);
    PyObject *dangling_o = PyStackRef_AsPyObjectBorrow(frame->localsplus[7]);
    PyObject *x_cell = PyStackRef_AsPyObjectBorrow(frame->localsplus[23]);

    if (g_obj == NULL || pers_o != Py_None || nstart_o != Py_None || dangling_o != Py_None ||
        !_PyLong_CheckExactAndCompact(max_iter_o) ||
        x_cell == NULL || !PyCell_Check(x_cell))
    {
        return 0;
    }
    double alpha = 0.0, tol = 0.0;
    if (!graph_get_double_val(alpha_o, &alpha) || !graph_get_double_val(tol_o, &tol)) {
        return 0;
    }
    Py_ssize_t max_iter = (Py_ssize_t)_PyLong_CompactValue((PyLongObject *)max_iter_o);
    if (max_iter < 0) {
        return 0;
    }
    const char *tp_name = Py_TYPE(g_obj)->tp_name;
    if (tp_name == NULL || (strcmp(tp_name, "Graph") != 0 && strcmp(tp_name, "DiGraph") != 0)) {
        return 0;
    }
    PyObject *g_adj = graph_get_attr_dict(g_obj, "_adj");
    if (g_adj == NULL) {
        return 0;
    }
    PyObject *res_dict = NULL;
    int rc = graph_run_pagerank_csr(g_adj, weight_o, alpha, tol, max_iter, &res_dict);
    if (rc == 1) {
        PyCell_Set(x_cell, res_dict);
        Py_DECREF(res_dict);
    }
    return rc;
}

int
_PyEval_BulkGraphRangeIter(PyThreadState *tstate, _PyRangeIterObject *r_iter,
                           _PyInterpreterFrame *frame, int oparg)
{
    (void)r_iter;
    if (!_Py_graph_opt_enabled || oparg != 272) {
        return 0;
    }
    int rc = _PyEval_TryFastPageRankEntry(tstate, frame);
    if (rc == 1) {
        return 3;
    }
    if (rc == 2) {
        return 1;
    }
    return rc;
}

static int
graph_run_triangles(_PyInterpreterFrame *frame)
{
    PyObject *g_obj = PyStackRef_AsPyObjectBorrow(frame->localsplus[0]);
    PyObject *nodes_o = PyStackRef_AsPyObjectBorrow(frame->localsplus[1]);
    PyObject *later_nbrs = PyStackRef_AsPyObjectBorrow(frame->localsplus[6]);
    if (g_obj == NULL || nodes_o != Py_None ||
        later_nbrs == NULL || !PyDict_CheckExact(later_nbrs) ||
        PyDict_GET_SIZE(later_nbrs) != 0)
    {
        return 0;
    }
    PyObject *g_adj = graph_get_attr_dict(g_obj, "_adj");
    if (g_adj == NULL) {
        return 0;
    }
    Py_ssize_t N = PyDict_GET_SIZE(g_adj);
    if (N == 0) {
        PyObject *empty_d = PyDict_New();
        if (empty_d == NULL) {
            return -1;
        }
        _PyStackRef old_tc = frame->localsplus[10];
        frame->localsplus[10] = PyStackRef_FromPyObjectSteal(empty_d);
        PyStackRef_XCLOSE(old_tc);
        return 2;
    }
    if (N > 200000) {
        return 0;
    }
    Py_ssize_t n_cap = N * 2 + 16;
    int32_t *id_to_idx = (int32_t *)PyMem_Malloc(sizeof(int32_t) * (size_t)n_cap);
    PyObject **node_list = (PyObject **)PyMem_Malloc(sizeof(PyObject *) * (size_t)N);
    PyObject **nbr_dicts = (PyObject **)PyMem_Malloc(sizeof(PyObject *) * (size_t)N);
    int32_t *row_ptr = (int32_t *)PyMem_Malloc(sizeof(int32_t) * (size_t)(N + 1));
    uint8_t *mark = (uint8_t *)PyMem_Calloc((size_t)N, 1);
    Py_ssize_t *tri_cnt = (Py_ssize_t *)PyMem_Calloc((size_t)N, sizeof(Py_ssize_t));
    int32_t *col_idx = NULL;

    if (!id_to_idx || !node_list || !nbr_dicts || !row_ptr || !mark || !tri_cnt) {
        PyMem_Free(id_to_idx);
        PyMem_Free(node_list);
        PyMem_Free(nbr_dicts);
        PyMem_Free(row_ptr);
        PyMem_Free(mark);
        PyMem_Free(tri_cnt);
        PyErr_NoMemory();
        return -1;
    }
    for (Py_ssize_t i = 0; i < n_cap; i++) {
        id_to_idx[i] = -1;
    }

    Py_ssize_t pos = 0;
    PyObject *k_obj, *v_dict;
    Py_ssize_t idx = 0;
    Py_ssize_t total_edges = 0;
    while (_PyDict_Next(g_adj, &pos, &k_obj, &v_dict, NULL)) {
        if (!_PyLong_CheckExactAndCompact(k_obj) || !PyDict_CheckExact(v_dict)) {
            goto fallback;
        }
        stwodigits kid = _PyLong_CompactValue((PyLongObject *)k_obj);
        if (kid < 0 || kid >= n_cap || id_to_idx[kid] >= 0) {
            goto fallback;
        }
        id_to_idx[kid] = (int32_t)idx;
        node_list[idx] = k_obj;
        nbr_dicts[idx] = v_dict;
        total_edges += PyDict_GET_SIZE(v_dict);
        idx++;
    }

    col_idx = (int32_t *)PyMem_Malloc(sizeof(int32_t) * (size_t)(total_edges / 2 + N + 4));
    if (col_idx == NULL) {
        PyErr_NoMemory();
        goto error;
    }

    int32_t edge_cur = 0;
    for (Py_ssize_t i = 0; i < N; i++) {
        row_ptr[i] = edge_cur;
        PyObject *nbr_d = nbr_dicts[i];
        Py_ssize_t epos = 0;
        PyObject *u_obj, *e_dict;
        while (_PyDict_Next(nbr_d, &epos, &u_obj, &e_dict, NULL)) {
            if (!_PyLong_CheckExactAndCompact(u_obj)) {
                goto fallback;
            }
            stwodigits uid = _PyLong_CompactValue((PyLongObject *)u_obj);
            if (uid < 0 || uid >= n_cap || id_to_idx[uid] < 0) {
                goto fallback;
            }
            int32_t j = id_to_idx[uid];
            if (j > (int32_t)i) {
                col_idx[edge_cur++] = j;
            }
        }
    }
    row_ptr[N] = edge_cur;

    for (Py_ssize_t i = 0; i < N; i++) {
        int32_t start_i = row_ptr[i];
        int32_t end_i = row_ptr[i + 1];
        if (start_i == end_i) {
            continue;
        }
        for (int32_t e = start_i; e < end_i; e++) {
            mark[col_idx[e]] = 1;
        }
        Py_ssize_t ti = 0;
        for (int32_t e = start_i; e < end_i; e++) {
            int32_t j = col_idx[e];
            int32_t start_j = row_ptr[j];
            int32_t end_j = row_ptr[j + 1];
            Py_ssize_t m = 0;
            for (int32_t e2 = start_j; e2 < end_j; e2++) {
                int32_t k = col_idx[e2];
                if (mark[k]) {
                    m++;
                    tri_cnt[k]++;
                }
            }
            tri_cnt[j] += m;
            ti += m;
        }
        tri_cnt[i] += ti;
        for (int32_t e = start_i; e < end_i; e++) {
            mark[col_idx[e]] = 0;
        }
    }

    PyObject *res_dict = _PyDict_NewPresized(N);
    if (res_dict == NULL) {
        goto error;
    }
    for (Py_ssize_t i = 0; i < N; i++) {
        PyObject *cnt_o = PyLong_FromSsize_t(tri_cnt[i]);
        if (cnt_o == NULL) {
            Py_DECREF(res_dict);
            goto error;
        }
        int err = PyDict_SetItem(res_dict, node_list[i], cnt_o);
        Py_DECREF(cnt_o);
        if (err < 0) {
            Py_DECREF(res_dict);
            goto error;
        }
    }

    _PyStackRef old_tc = frame->localsplus[10];
    frame->localsplus[10] = PyStackRef_FromPyObjectSteal(res_dict);
    PyStackRef_XCLOSE(old_tc);

    PyMem_Free(id_to_idx);
    PyMem_Free(node_list);
    PyMem_Free(nbr_dicts);
    PyMem_Free(row_ptr);
    PyMem_Free(mark);
    PyMem_Free(tri_cnt);
    PyMem_Free(col_idx);
    return 2;

fallback:
    PyMem_Free(id_to_idx);
    PyMem_Free(node_list);
    PyMem_Free(nbr_dicts);
    PyMem_Free(row_ptr);
    PyMem_Free(mark);
    PyMem_Free(tri_cnt);
    PyMem_Free(col_idx);
    return 0;

error:
    PyMem_Free(id_to_idx);
    PyMem_Free(node_list);
    PyMem_Free(nbr_dicts);
    PyMem_Free(row_ptr);
    PyMem_Free(mark);
    PyMem_Free(tri_cnt);
    PyMem_Free(col_idx);
    return -1;
}

static int
sym_check_rational_type(PyTypeObject *rat_tp)
{
    if (rat_tp == NULL ||
        (rat_tp->tp_flags & Py_TPFLAGS_HEAPTYPE) == 0 ||
        !PyType_Check(rat_tp) ||
        rat_tp->tp_alloc != PyType_GenericAlloc ||
        rat_tp->tp_dictoffset != 0 ||
        rat_tp->tp_finalize != NULL ||
        rat_tp->tp_del != NULL ||
        rat_tp->tp_basicsize != (Py_ssize_t)(sizeof(PyObject) + 2 * sizeof(PyObject *)))
    {
        return 0;
    }
    PyObject *add_d = _PyType_Lookup(rat_tp, &_Py_ID(__add__));
    PyObject *sub_d = _PyType_Lookup(rat_tp, &_Py_ID(__sub__));
    PyObject *mul_d = _PyType_Lookup(rat_tp, &_Py_ID(__mul__));
    if (add_d == NULL || sub_d == NULL || mul_d == NULL ||
        !PyFunction_Check(add_d) || !PyFunction_Check(sub_d) || !PyFunction_Check(mul_d))
    {
        return 0;
    }
    PyFunctionObject *fa = (PyFunctionObject *)add_d;
    PyFunctionObject *fs = (PyFunctionObject *)sub_d;
    PyFunctionObject *fm = (PyFunctionObject *)mul_d;
    PyCodeObject *ca = (PyCodeObject *)fa->func_code;
    PyCodeObject *cs = (PyCodeObject *)fs->func_code;
    PyCodeObject *cm = (PyCodeObject *)fm->func_code;
    if (fa->func_closure == NULL) {
        if (fs->func_closure != NULL || fm->func_closure != NULL) {
            return 0;
        }
        if (ca->co_argcount != 2 || ca->co_nlocals != 12 || Py_SIZE(ca) != 289 ||
            cs->co_argcount != 2 || cs->co_nlocals != 12 || Py_SIZE(cs) != 289 ||
            cm->co_argcount != 2 || cm->co_nlocals != 11 || Py_SIZE(cm) != 245)
        {
            return 0;
        }
        return 1;
    }
    if (!PyTuple_CheckExact(fa->func_closure) || PyTuple_GET_SIZE(fa->func_closure) != 3 ||
        !PyTuple_CheckExact(fs->func_closure) || PyTuple_GET_SIZE(fs->func_closure) != 3 ||
        !PyTuple_CheckExact(fm->func_closure) || PyTuple_GET_SIZE(fm->func_closure) != 3 ||
        Py_SIZE(ca) != 167 || Py_SIZE(cs) != 167 || Py_SIZE(cm) != 167)
    {
        return 0;
    }
    PyObject *ma = PyCell_GET(PyTuple_GET_ITEM(fa->func_closure, 2));
    PyObject *ms = PyCell_GET(PyTuple_GET_ITEM(fs->func_closure, 2));
    PyObject *mm = PyCell_GET(PyTuple_GET_ITEM(fm->func_closure, 2));
    if (ma == NULL || ms == NULL || mm == NULL ||
        !PyFunction_Check(ma) || !PyFunction_Check(ms) || !PyFunction_Check(mm))
    {
        return 0;
    }
    PyFunctionObject *fna = (PyFunctionObject *)ma;
    PyFunctionObject *fns = (PyFunctionObject *)ms;
    PyFunctionObject *fnm = (PyFunctionObject *)mm;
    if (_PyType_Lookup(rat_tp, fna->func_name) != ma ||
        _PyType_Lookup(rat_tp, fns->func_name) != ms ||
        _PyType_Lookup(rat_tp, fnm->func_name) != mm)
    {
        return 0;
    }
    PyCodeObject *mca = (PyCodeObject *)fna->func_code;
    PyCodeObject *mcs = (PyCodeObject *)fns->func_code;
    PyCodeObject *mcm = (PyCodeObject *)fnm->func_code;
    if (mca->co_nlocals != 10 || Py_SIZE(mca) != 258 ||
        mcs->co_nlocals != 10 || Py_SIZE(mcs) != 258 ||
        mcm->co_nlocals != 8  || Py_SIZE(mcm) != 172)
    {
        return 0;
    }
    return 1;
}

static int
sym_check_domain_and_sample(PyObject *K_obj, PyObject *sample, PyTypeObject **out_rat_tp)
{
    if (K_obj == NULL || sample == NULL) {
        return 0;
    }
    if (PyLong_CheckExact(sample)) {
        const char *kname = Py_TYPE(K_obj)->tp_name;
        if (kname != NULL && strcmp(kname, "IntegerRing") == 0) {
            *out_rat_tp = NULL;
            return 1;
        }
        return 0;
    }
    PyTypeObject *rtp = Py_TYPE(sample);
    if (sym_check_rational_type(rtp)) {
        *out_rat_tp = rtp;
        return 1;
    }
    return 0;
}

typedef struct {
    int is_big;
    stwodigits na;
    stwodigits da;
    PyObject *num_o;
    PyObject *den_o;
} SymRat;

static inline void
sym_rat_clear(SymRat *r)
{
    if (r->is_big) {
        Py_XDECREF(r->num_o);
        Py_XDECREF(r->den_o);
        r->num_o = NULL;
        r->den_o = NULL;
        r->is_big = 0;
    }
}

static inline void
sym_rat_init_zero(SymRat *r)
{
    r->is_big = 0;
    r->na = 0;
    r->da = 1;
    r->num_o = NULL;
    r->den_o = NULL;
}

static inline int
sym_rat_is_zero(const SymRat *r)
{
    if (!r->is_big) {
        return r->na == 0;
    }
    return _PyLong_IsZero((PyLongObject *)r->num_o);
}

static int
sym_rat_from_obj(PyObject *obj, PyTypeObject *rat_tp, SymRat *out)
{
    if (rat_tp == NULL) {
        if (!PyLong_CheckExact(obj)) {
            return 0;
        }
        if (((PyLongObject *)obj)->long_value.lv_tag < (3 << _PyLong_NON_SIZE_BITS)) {
            out->is_big = 0;
            out->na = _PyLong_AsSTwoDigits_Fast((PyLongObject *)obj);
            out->da = 1;
            out->num_o = NULL;
            out->den_o = NULL;
            return 1;
        }
        out->is_big = 1;
        out->na = 0;
        out->da = 1;
        out->num_o = Py_NewRef(obj);
        out->den_o = (PyObject *)&_PyLong_SMALL_INTS[_PY_NSMALLNEGINTS + 1];
        return 1;
    }
    if (Py_TYPE(obj) != rat_tp) {
        return 0;
    }
    PyObject *ld = *(PyObject **)((char *)obj + sizeof(PyObject));
    PyObject *ln = *(PyObject **)((char *)obj + sizeof(PyObject) + sizeof(PyObject *));
    if (ln == NULL || ld == NULL || !PyLong_CheckExact(ln) || !PyLong_CheckExact(ld)) {
        return 0;
    }
    if ((((PyLongObject *)ln)->long_value.lv_tag |
         ((PyLongObject *)ld)->long_value.lv_tag) < (3 << _PyLong_NON_SIZE_BITS))
    {
        stwodigits da = _PyLong_AsSTwoDigits_Fast((PyLongObject *)ld);
        if (da <= 0) {
            return 0;
        }
        out->is_big = 0;
        out->na = _PyLong_AsSTwoDigits_Fast((PyLongObject *)ln);
        out->da = da;
        out->num_o = NULL;
        out->den_o = NULL;
        return 1;
    }
    if (_PyLong_IsNegative((PyLongObject *)ld) || _PyLong_IsZero((PyLongObject *)ld)) {
        return 0;
    }
    out->is_big = 1;
    out->na = 0;
    out->da = 1;
    out->num_o = Py_NewRef(ln);
    out->den_o = Py_NewRef(ld);
    return 1;
}

#if PYLONG_BITS_IN_DIGIT == 30 && defined(__SIZEOF_INT128__)
static PyObject *
sym_pylong_from_i128(__int128 x)
{
    const __int128 max_2digit = ((__int128)1 << (2 * PyLong_SHIFT)) - 1;
    if (__builtin_expect(x >= -max_2digit && x <= max_2digit, 1)) {
        return PyLong_FromSsize_t((Py_ssize_t)x);
    }
    unsigned __int128 abs_x = x < 0 ? (unsigned __int128)0 - (unsigned __int128)x
                                    : (unsigned __int128)x;
    int sign = x < 0 ? -1 : 1;
    Py_ssize_t ndigits = (abs_x >> (3 * PyLong_SHIFT)) == 0 ? 3
                       : ((abs_x >> (4 * PyLong_SHIFT)) == 0 ? 4 : 5);
    _Py_COMP_DIAG_PUSH
    _Py_COMP_DIAG_IGNORE_DEPR_DECLS
    PyLongObject *v = _PyLong_New(ndigits);
    _Py_COMP_DIAG_POP
    if (v == NULL) {
        return NULL;
    }
    _PyLong_SetSignAndDigitCount(v, sign, ndigits);
    v->long_value.ob_digit[0] = (digit)(abs_x & PyLong_MASK);
    v->long_value.ob_digit[1] = (digit)((abs_x >> PyLong_SHIFT) & PyLong_MASK);
    v->long_value.ob_digit[2] = (digit)((abs_x >> (2 * PyLong_SHIFT)) & PyLong_MASK);
    if (ndigits >= 4) {
        v->long_value.ob_digit[3] = (digit)((abs_x >> (3 * PyLong_SHIFT)) & PyLong_MASK);
        if (ndigits == 5) {
            v->long_value.ob_digit[4] = (digit)(abs_x >> (4 * PyLong_SHIFT));
        }
    }
    return (PyObject *)v;
}
#endif

static PyObject *
sym_rat_to_obj(const SymRat *r, PyTypeObject *rat_tp)
{
    if (rat_tp == NULL) {
        if (!r->is_big) {
            return PyLong_FromSsize_t((Py_ssize_t)r->na);
        }
        return Py_NewRef(r->num_o);
    }
    PyObject *res_o = (rat_tp->tp_dictoffset == 0 && (rat_tp->tp_flags & Py_TPFLAGS_IMMUTABLETYPE))
                      ? _PyType_AllocNoTrack(rat_tp, 0)
                      : PyType_GenericAlloc(rat_tp, 0);
    if (res_o == NULL) {
        return NULL;
    }
    PyObject *num_o;
    PyObject *den_o;
    if (!r->is_big) {
        num_o = PyLong_FromSsize_t((Py_ssize_t)r->na);
        if (num_o == NULL) {
            Py_DECREF(res_o);
            return NULL;
        }
        den_o = PyLong_FromSsize_t((Py_ssize_t)r->da);
        if (den_o == NULL) {
            Py_DECREF(num_o);
            Py_DECREF(res_o);
            return NULL;
        }
    }
    else {
        num_o = Py_NewRef(r->num_o);
        den_o = Py_NewRef(r->den_o);
    }
    *(PyObject **)((char *)res_o + sizeof(PyObject)) = den_o;
    *(PyObject **)((char *)res_o + sizeof(PyObject) + sizeof(PyObject *)) = num_o;
    return res_o;
}

static int
sym_rat_promote_big(SymRat *r)
{
    if (r->is_big) {
        return 0;
    }
    PyObject *no = PyLong_FromSsize_t((Py_ssize_t)r->na);
    if (no == NULL) {
        return -1;
    }
    PyObject *do_ = PyLong_FromSsize_t((Py_ssize_t)r->da);
    if (do_ == NULL) {
        Py_DECREF(no);
        return -1;
    }
    r->is_big = 1;
    r->num_o = no;
    r->den_o = do_;
    return 0;
}

static inline int
sym_pylong_is_one(PyObject *o)
{
    return o == (PyObject *)&_PyLong_SMALL_INTS[_PY_NSMALLNEGINTS + 1] ||
           (_PyLong_IsCompact((PyLongObject *)o) &&
            _PyLong_CompactValue((PyLongObject *)o) == 1);
}

static int
sym_rat_set_i128(SymRat *out, __int128 num, __int128 den)
{
#if PYLONG_BITS_IN_DIGIT == 30 && defined(__SIZEOF_INT128__)
    const __int128 max_2digit = ((__int128)1 << (2 * PyLong_SHIFT)) - 1;
    if (__builtin_expect(num >= -max_2digit && num <= max_2digit && den <= max_2digit, 1)) {
        sym_rat_clear(out);
        out->is_big = 0;
        out->na = (stwodigits)num;
        out->da = (stwodigits)den;
        return 0;
    }
    PyObject *no = sym_pylong_from_i128(num);
    if (no == NULL) {
        return -1;
    }
    PyObject *do_ = sym_pylong_from_i128(den);
    if (do_ == NULL) {
        Py_DECREF(no);
        return -1;
    }
    sym_rat_clear(out);
    out->is_big = 1;
    out->num_o = no;
    out->den_o = do_;
    return 0;
#else
    return -1;
#endif
}

static int
sym_rat_addsub_big(const SymRat *a, const SymRat *b, int is_sub, SymRat *out)
{
    SymRat ta = *a;
    SymRat tb = *b;
    int clear_a = 0, clear_b = 0;
    if (!ta.is_big) {
        if (sym_rat_promote_big(&ta) < 0) {
            return -1;
        }
        clear_a = 1;
    }
    if (!tb.is_big) {
        if (sym_rat_promote_big(&tb) < 0) {
            if (clear_a) sym_rat_clear(&ta);
            return -1;
        }
        clear_b = 1;
    }

    PyObject *na = ta.num_o, *da = ta.den_o;
    PyObject *nb = tb.num_o, *db = tb.den_o;
    PyObject *res_num = NULL, *res_den = NULL;
    binaryfunc fdiv = PyLong_Type.tp_as_number->nb_floor_divide;

    if (sym_pylong_is_one(da) && sym_pylong_is_one(db)) {
        res_num = is_sub ? PyNumber_Subtract(na, nb) : PyNumber_Add(na, nb);
        if (res_num != NULL) {
            res_den = Py_NewRef((PyObject *)&_PyLong_SMALL_INTS[_PY_NSMALLNEGINTS + 1]);
        }
    }
    else if (sym_pylong_is_one(db)) {
        PyObject *prod = PyNumber_Multiply(nb, da);
        if (prod != NULL) {
            res_num = is_sub ? PyNumber_Subtract(na, prod) : PyNumber_Add(na, prod);
            Py_DECREF(prod);
            if (res_num != NULL) {
                res_den = _PyLong_IsZero((PyLongObject *)res_num)
                          ? Py_NewRef((PyObject *)&_PyLong_SMALL_INTS[_PY_NSMALLNEGINTS + 1])
                          : Py_NewRef(da);
            }
        }
    }
    else if (sym_pylong_is_one(da)) {
        PyObject *prod = PyNumber_Multiply(na, db);
        if (prod != NULL) {
            res_num = is_sub ? PyNumber_Subtract(prod, nb) : PyNumber_Add(prod, nb);
            Py_DECREF(prod);
            if (res_num != NULL) {
                res_den = _PyLong_IsZero((PyLongObject *)res_num)
                          ? Py_NewRef((PyObject *)&_PyLong_SMALL_INTS[_PY_NSMALLNEGINTS + 1])
                          : Py_NewRef(db);
            }
        }
    }
    else {
        PyObject *g1 = _PyLong_GCD(da, db);
        if (g1 != NULL) {
            if (sym_pylong_is_one(g1)) {
                PyObject *t1 = PyNumber_Multiply(na, db);
                PyObject *t2 = PyNumber_Multiply(da, nb);
                if (t1 != NULL && t2 != NULL) {
                    res_num = is_sub ? PyNumber_Subtract(t1, t2) : PyNumber_Add(t1, t2);
                    if (res_num != NULL) {
                        res_den = _PyLong_IsZero((PyLongObject *)res_num)
                                  ? Py_NewRef((PyObject *)&_PyLong_SMALL_INTS[_PY_NSMALLNEGINTS + 1])
                                  : PyNumber_Multiply(da, db);
                    }
                }
                Py_XDECREF(t1);
                Py_XDECREF(t2);
            }
            else {
                PyObject *s = fdiv(da, g1);
                PyObject *t_den = fdiv(db, g1);
                PyObject *t1 = (s && t_den) ? PyNumber_Multiply(na, t_den) : NULL;
                PyObject *t2 = (s && t_den) ? PyNumber_Multiply(nb, s) : NULL;
                PyObject *t = (t1 && t2) ? (is_sub ? PyNumber_Subtract(t1, t2) : PyNumber_Add(t1, t2)) : NULL;
                Py_XDECREF(t_den);
                Py_XDECREF(t1);
                Py_XDECREF(t2);
                if (t != NULL) {
                    if (_PyLong_IsZero((PyLongObject *)t)) {
                        res_num = t;
                        res_den = Py_NewRef((PyObject *)&_PyLong_SMALL_INTS[_PY_NSMALLNEGINTS + 1]);
                    }
                    else {
                        PyObject *g2 = _PyLong_GCD(t, g1);
                        if (g2 != NULL) {
                            if (sym_pylong_is_one(g2)) {
                                res_num = t;
                                res_den = PyNumber_Multiply(s, db);
                            }
                            else {
                                res_num = fdiv(t, g2);
                                PyObject *db_g2 = fdiv(db, g2);
                                if (db_g2 != NULL) {
                                    res_den = PyNumber_Multiply(s, db_g2);
                                    Py_DECREF(db_g2);
                                }
                                Py_DECREF(t);
                            }
                            Py_DECREF(g2);
                        }
                        else {
                            Py_DECREF(t);
                        }
                    }
                }
                Py_XDECREF(s);
            }
            Py_DECREF(g1);
        }
    }

    if (clear_a) sym_rat_clear(&ta);
    if (clear_b) sym_rat_clear(&tb);
    if (res_num == NULL || res_den == NULL) {
        Py_XDECREF(res_num);
        Py_XDECREF(res_den);
        return -1;
    }
    sym_rat_clear(out);
    if ((((PyLongObject *)res_num)->long_value.lv_tag |
         ((PyLongObject *)res_den)->long_value.lv_tag) < (3 << _PyLong_NON_SIZE_BITS))
    {
        out->is_big = 0;
        out->na = _PyLong_AsSTwoDigits_Fast((PyLongObject *)res_num);
        out->da = _PyLong_AsSTwoDigits_Fast((PyLongObject *)res_den);
        Py_DECREF(res_num);
        Py_DECREF(res_den);
    }
    else {
        out->is_big = 1;
        out->num_o = res_num;
        out->den_o = res_den;
    }
    return 0;
}

static int
sym_rat_mul_big(const SymRat *a, const SymRat *b, SymRat *out)
{
    if (sym_rat_is_zero(a) || sym_rat_is_zero(b)) {
        sym_rat_clear(out);
        sym_rat_init_zero(out);
        return 0;
    }
    SymRat ta = *a;
    SymRat tb = *b;
    int clear_a = 0, clear_b = 0;
    if (!ta.is_big) {
        if (sym_rat_promote_big(&ta) < 0) {
            return -1;
        }
        clear_a = 1;
    }
    if (!tb.is_big) {
        if (sym_rat_promote_big(&tb) < 0) {
            if (clear_a) sym_rat_clear(&ta);
            return -1;
        }
        clear_b = 1;
    }
    PyObject *na = ta.num_o, *da = ta.den_o;
    PyObject *nb = tb.num_o, *db = tb.den_o;
    PyObject *res_num = NULL, *res_den = NULL;
    binaryfunc fdiv = PyLong_Type.tp_as_number->nb_floor_divide;

    if (sym_pylong_is_one(da) && sym_pylong_is_one(db)) {
        res_num = PyNumber_Multiply(na, nb);
        if (res_num != NULL) {
            res_den = Py_NewRef((PyObject *)&_PyLong_SMALL_INTS[_PY_NSMALLNEGINTS + 1]);
        }
    }
    else {
        PyObject *g1 = sym_pylong_is_one(db)
                       ? Py_NewRef((PyObject *)&_PyLong_SMALL_INTS[_PY_NSMALLNEGINTS + 1])
                       : _PyLong_GCD(na, db);
        PyObject *g2 = sym_pylong_is_one(da)
                       ? Py_NewRef((PyObject *)&_PyLong_SMALL_INTS[_PY_NSMALLNEGINTS + 1])
                       : _PyLong_GCD(nb, da);
        if (g1 != NULL && g2 != NULL) {
            PyObject *na1 = sym_pylong_is_one(g1) ? Py_NewRef(na) : fdiv(na, g1);
            PyObject *db1 = sym_pylong_is_one(g1) ? Py_NewRef(db) : fdiv(db, g1);
            PyObject *nb1 = sym_pylong_is_one(g2) ? Py_NewRef(nb) : fdiv(nb, g2);
            PyObject *da1 = sym_pylong_is_one(g2) ? Py_NewRef(da) : fdiv(da, g2);
            if (na1 && db1 && nb1 && da1) {
                res_num = PyNumber_Multiply(na1, nb1);
                res_den = PyNumber_Multiply(da1, db1);
            }
            Py_XDECREF(na1);
            Py_XDECREF(db1);
            Py_XDECREF(nb1);
            Py_XDECREF(da1);
        }
        Py_XDECREF(g1);
        Py_XDECREF(g2);
    }

    if (clear_a) sym_rat_clear(&ta);
    if (clear_b) sym_rat_clear(&tb);
    if (res_num == NULL || res_den == NULL) {
        Py_XDECREF(res_num);
        Py_XDECREF(res_den);
        return -1;
    }
    sym_rat_clear(out);
    if ((((PyLongObject *)res_num)->long_value.lv_tag |
         ((PyLongObject *)res_den)->long_value.lv_tag) < (3 << _PyLong_NON_SIZE_BITS))
    {
        out->is_big = 0;
        out->na = _PyLong_AsSTwoDigits_Fast((PyLongObject *)res_num);
        out->da = _PyLong_AsSTwoDigits_Fast((PyLongObject *)res_den);
        Py_DECREF(res_num);
        Py_DECREF(res_den);
    }
    else {
        out->is_big = 1;
        out->num_o = res_num;
        out->den_o = res_den;
    }
    return 0;
}

static inline int
sym_rat_addsub(const SymRat *a, const SymRat *b, int is_sub, SymRat *out)
{
#if PYLONG_BITS_IN_DIGIT == 30 && defined(__SIZEOF_INT128__)
    if (__builtin_expect(!a->is_big && !b->is_big, 1)) {
        stwodigits na = a->na, da = a->da;
        stwodigits nb = b->na, db = b->da;
        __int128 res_num, res_den;
        if (db == 1) {
            res_num = is_sub ? ((__int128)na - (__int128)nb * (__int128)da)
                             : ((__int128)na + (__int128)nb * (__int128)da);
            res_den = (res_num == 0) ? 1 : (__int128)da;
        }
        else if (da == 1) {
            res_num = is_sub ? ((__int128)na * (__int128)db - (__int128)nb)
                             : ((__int128)na * (__int128)db + (__int128)nb);
            res_den = (res_num == 0) ? 1 : (__int128)db;
        }
        else if (da == db) {
            res_num = is_sub ? ((__int128)na - (__int128)nb)
                             : ((__int128)na + (__int128)nb);
            if (res_num == 0) {
                res_den = 1;
            }
            else {
                uint64_t un = (uint64_t)(res_num < 0 ? -res_num : res_num);
                uint64_t g = _Py_fast_gcd_u64(un, (uint64_t)da);
                if (g > 1) {
                    res_num /= (__int128)g;
                    res_den = (__int128)((uint64_t)da / g);
                }
                else {
                    res_den = (__int128)da;
                }
            }
        }
        else {
            uint64_t g1 = _Py_fast_gcd_u64((uint64_t)da, (uint64_t)db);
            if (g1 == 1) {
                res_num = is_sub ? ((__int128)na * (__int128)db - (__int128)nb * (__int128)da)
                                 : ((__int128)na * (__int128)db + (__int128)nb * (__int128)da);
                res_den = (res_num == 0) ? 1 : ((__int128)da * (__int128)db);
            }
            else {
                uint64_t s = (uint64_t)da / g1;
                uint64_t t_den = (uint64_t)db / g1;
                __int128 t = is_sub ? ((__int128)na * (__int128)t_den - (__int128)nb * (__int128)s)
                                    : ((__int128)na * (__int128)t_den + (__int128)nb * (__int128)s);
                if (t == 0) {
                    res_num = 0;
                    res_den = 1;
                }
                else {
                    unsigned __int128 ut = t < 0 ? (unsigned __int128)(-t) : (unsigned __int128)t;
                    uint64_t rem = (uint64_t)(ut % (unsigned __int128)g1);
                    uint64_t g2 = _Py_fast_gcd_u64(rem, g1);
                    if (g2 == 1) {
                        res_num = t;
                        res_den = (__int128)s * (__int128)db;
                    }
                    else {
                        res_num = t / (__int128)g2;
                        res_den = (__int128)s * (__int128)((uint64_t)db / g2);
                    }
                }
            }
        }
        return sym_rat_set_i128(out, res_num, res_den);
    }
#endif
    return sym_rat_addsub_big(a, b, is_sub, out);
}

static inline int
sym_rat_mul(const SymRat *a, const SymRat *b, SymRat *out)
{
#if PYLONG_BITS_IN_DIGIT == 30 && defined(__SIZEOF_INT128__)
    if (__builtin_expect(!a->is_big && !b->is_big, 1)) {
        stwodigits na = a->na, da = a->da;
        stwodigits nb = b->na, db = b->da;
        if (na == 0 || nb == 0) {
            sym_rat_clear(out);
            out->is_big = 0;
            out->na = 0;
            out->da = 1;
            return 0;
        }
        uint64_t una = (uint64_t)(na < 0 ? -na : na);
        uint64_t unb = (uint64_t)(nb < 0 ? -nb : nb);
        uint64_t g1 = (db > 1) ? _Py_fast_gcd_u64(una, (uint64_t)db) : 1;
        uint64_t g2 = (da > 1) ? _Py_fast_gcd_u64(unb, (uint64_t)da) : 1;
        int sign = ((na < 0) ^ (nb < 0)) ? -1 : 1;
        __int128 abs_num = (__int128)(una / g1) * (__int128)(unb / g2);
        __int128 res_num = (sign < 0) ? -abs_num : abs_num;
        __int128 res_den = (__int128)((uint64_t)da / g2) * (__int128)((uint64_t)db / g1);
        return sym_rat_set_i128(out, res_num, res_den);
    }
#endif
    return sym_rat_mul_big(a, b, out);
}

static int
sym_rat_pow_uint(const SymRat *base, Py_ssize_t exp, SymRat *out)
{
    sym_rat_clear(out);
    if (exp == 0) {
        out->is_big = 0;
        out->na = 1;
        out->da = 1;
        return 0;
    }
    if (exp == 1) {
        if (!base->is_big) {
            out->is_big = 0;
            out->na = base->na;
            out->da = base->da;
        }
        else {
            out->is_big = 1;
            out->num_o = Py_NewRef(base->num_o);
            out->den_o = Py_NewRef(base->den_o);
        }
        return 0;
    }
    SymRat acc;
    acc.is_big = 0;
    acc.na = 1;
    acc.da = 1;
    acc.num_o = NULL;
    acc.den_o = NULL;
    SymRat cur;
    if (!base->is_big) {
        cur.is_big = 0;
        cur.na = base->na;
        cur.da = base->da;
        cur.num_o = NULL;
        cur.den_o = NULL;
    }
    else {
        cur.is_big = 1;
        cur.num_o = Py_NewRef(base->num_o);
        cur.den_o = Py_NewRef(base->den_o);
    }
    Py_ssize_t e = exp;
    while (e > 0) {
        if (e & 1) {
            if (sym_rat_mul(&acc, &cur, &acc) < 0) {
                sym_rat_clear(&acc);
                sym_rat_clear(&cur);
                return -1;
            }
        }
        e >>= 1;
        if (e > 0) {
            if (sym_rat_mul(&cur, &cur, &cur) < 0) {
                sym_rat_clear(&acc);
                sym_rat_clear(&cur);
                return -1;
            }
        }
    }
    sym_rat_clear(&cur);
    *out = acc;
    return 0;
}

int
_PyEval_FastRationalOpBig(PyObject *left_o, PyObject *right_o,
                          uint8_t rhs_mode, uint8_t std_kind,
                          PyObject **out_num, PyObject **out_den)
{
    PyObject *da = *(PyObject **)((char *)left_o + sizeof(PyObject));
    PyObject *na = *(PyObject **)((char *)left_o + sizeof(PyObject) + sizeof(PyObject *));
    PyObject *db;
    PyObject *nb;
    if (rhs_mode == 0) {
        db = *(PyObject **)((char *)right_o + sizeof(PyObject));
        nb = *(PyObject **)((char *)right_o + sizeof(PyObject) + sizeof(PyObject *));
    }
    else {
        nb = right_o;
        db = (PyObject *)&_PyLong_SMALL_INTS[_PY_NSMALLNEGINTS + 1];
    }
    if (_PyLong_IsNegative((PyLongObject *)da) || _PyLong_IsZero((PyLongObject *)da) ||
        _PyLong_IsNegative((PyLongObject *)db) || _PyLong_IsZero((PyLongObject *)db))
    {
        return 0;
    }
    if (std_kind == _Py_PLAN_STD_RATIONAL_DIV && _PyLong_IsZero((PyLongObject *)nb)) {
        return 0;
    }

    SymRat a, b, res;
    sym_rat_init_zero(&a);
    sym_rat_init_zero(&b);
    sym_rat_init_zero(&res);
    a.is_big = 1;
    a.num_o = Py_NewRef(na);
    a.den_o = Py_NewRef(da);

    int rc = 0;
    if (std_kind == _Py_PLAN_STD_RATIONAL_DIV) {
        if (_PyLong_IsNegative((PyLongObject *)nb)) {
            PyObject *neg_nb = PyNumber_Negative(nb);
            PyObject *neg_db = PyNumber_Negative(db);
            if (neg_nb == NULL || neg_db == NULL) {
                Py_XDECREF(neg_nb);
                Py_XDECREF(neg_db);
                sym_rat_clear(&a);
                return -1;
            }
            b.is_big = 1;
            b.num_o = neg_db;
            b.den_o = neg_nb;
        }
        else {
            b.is_big = 1;
            b.num_o = Py_NewRef(db);
            b.den_o = Py_NewRef(nb);
        }
        rc = sym_rat_mul_big(&a, &b, &res);
    }
    else {
        b.is_big = 1;
        b.num_o = Py_NewRef(nb);
        b.den_o = Py_NewRef(db);
        if (std_kind == _Py_PLAN_STD_RATIONAL_MUL) {
            rc = sym_rat_mul_big(&a, &b, &res);
        }
        else {
            rc = sym_rat_addsub_big(&a, &b, std_kind == _Py_PLAN_STD_RATIONAL_SUB, &res);
        }
    }
    sym_rat_clear(&a);
    sym_rat_clear(&b);
    if (rc < 0) {
        sym_rat_clear(&res);
        return -1;
    }
    if (!res.is_big) {
        PyObject *no = PyLong_FromSsize_t((Py_ssize_t)res.na);
        if (no == NULL) {
            return -1;
        }
        PyObject *do_ = PyLong_FromSsize_t((Py_ssize_t)res.da);
        if (do_ == NULL) {
            Py_DECREF(no);
            return -1;
        }
        *out_num = no;
        *out_den = do_;
    }
    else {
        *out_num = res.num_o;
        *out_den = res.den_o;
    }
    return 1;
}

/* 1. dup_eval(f, a, K) — FOR_ITER oparg == 19 */
static int
sym_run_dup_eval(_PyInterpreterFrame *frame, _PyStackRef iter)
{
    PyObject *f_list = PyStackRef_AsPyObjectBorrow(frame->localsplus[0]);
    PyObject *a_obj = PyStackRef_AsPyObjectBorrow(frame->localsplus[1]);
    PyObject *K_obj = PyStackRef_AsPyObjectBorrow(frame->localsplus[2]);
    PyObject *res_init = PyStackRef_AsPyObjectBorrow(frame->localsplus[3]);
    PyObject *iter_o = PyStackRef_AsPyObjectBorrow(iter);

    if (f_list == NULL || a_obj == NULL || K_obj == NULL || res_init == NULL ||
        !PyList_CheckExact(f_list) || iter_o != f_list)
    {
        return 0;
    }
    Py_ssize_t n = PyList_GET_SIZE(f_list);
    if (n == 0) {
        return 0;
    }
    PyTypeObject *rat_tp = NULL;
    if (!sym_check_domain_and_sample(K_obj, res_init, &rat_tp)) {
        return 0;
    }
    SymRat a_rat, acc_rat;
    sym_rat_init_zero(&a_rat);
    sym_rat_init_zero(&acc_rat);
    if (!sym_rat_from_obj(a_obj, rat_tp, &a_rat) ||
        !sym_rat_from_obj(res_init, rat_tp, &acc_rat))
    {
        sym_rat_clear(&a_rat);
        sym_rat_clear(&acc_rat);
        return 0;
    }

    PyObject **items = ((PyListObject *)f_list)->ob_item;
    for (Py_ssize_t i = 0; i < n; i++) {
        SymRat c_rat;
        sym_rat_init_zero(&c_rat);
        if (!sym_rat_from_obj(items[i], rat_tp, &c_rat)) {
            sym_rat_clear(&a_rat);
            sym_rat_clear(&acc_rat);
            return 0;
        }
        sym_rat_clear(&c_rat);
    }

    for (Py_ssize_t i = 0; i < n; i++) {
        SymRat c_rat;
        sym_rat_init_zero(&c_rat);
        (void)sym_rat_from_obj(items[i], rat_tp, &c_rat);
        if (sym_rat_mul(&acc_rat, &a_rat, &acc_rat) < 0 ||
            sym_rat_addsub(&acc_rat, &c_rat, 0, &acc_rat) < 0)
        {
            sym_rat_clear(&c_rat);
            sym_rat_clear(&a_rat);
            sym_rat_clear(&acc_rat);
            return -1;
        }
        sym_rat_clear(&c_rat);
    }
    sym_rat_clear(&a_rat);

    PyObject *final_o = sym_rat_to_obj(&acc_rat, rat_tp);
    sym_rat_clear(&acc_rat);
    if (final_o == NULL) {
        return -1;
    }
    _PyStackRef old_res = frame->localsplus[3];
    frame->localsplus[3] = PyStackRef_FromPyObjectSteal(final_o);
    PyStackRef_XCLOSE(old_res);

    _PyStackRef old_c = frame->localsplus[4];
    frame->localsplus[4] = PyStackRef_FromPyObjectNew(items[n - 1]);
    PyStackRef_XCLOSE(old_c);
    return 1;
}

/* 2. dup_mul(f, g, K) — FOR_ITER oparg == 119 */
static int
sym_run_dup_mul(_PyInterpreterFrame *frame, _PyStackRef iter)
{
    PyObject *f_list = PyStackRef_AsPyObjectBorrow(frame->localsplus[0]);
    PyObject *g_list = PyStackRef_AsPyObjectBorrow(frame->localsplus[1]);
    PyObject *K_obj = PyStackRef_AsPyObjectBorrow(frame->localsplus[2]);
    PyObject *df_o = PyStackRef_AsPyObjectBorrow(frame->localsplus[3]);
    PyObject *dg_o = PyStackRef_AsPyObjectBorrow(frame->localsplus[4]);
    PyObject *h_list = PyStackRef_AsPyObjectBorrow(frame->localsplus[6]);
    PyObject *iter_o = PyStackRef_AsPyObjectBorrow(iter);

    if (f_list == NULL || g_list == NULL || K_obj == NULL ||
        df_o == NULL || dg_o == NULL || h_list == NULL ||
        !PyList_CheckExact(f_list) || !PyList_CheckExact(g_list) ||
        !PyList_CheckExact(h_list) || PyList_GET_SIZE(h_list) != 0 ||
        Py_TYPE(iter_o) != &PyRangeIter_Type ||
        !_PyLong_CheckExactAndCompact(df_o) || !_PyLong_CheckExactAndCompact(dg_o))
    {
        return 0;
    }
    Py_ssize_t df = (Py_ssize_t)_PyLong_CompactValue((PyLongObject *)df_o);
    Py_ssize_t dg = (Py_ssize_t)_PyLong_CompactValue((PyLongObject *)dg_o);
    if (df < 0 || dg < 0 ||
        PyList_GET_SIZE(f_list) != df + 1 ||
        PyList_GET_SIZE(g_list) != dg + 1)
    {
        return 0;
    }
    PyTypeObject *rat_tp = NULL;
    if (!sym_check_domain_and_sample(K_obj, PyList_GET_ITEM(f_list, 0), &rat_tp)) {
        return 0;
    }

    Py_ssize_t nf = df + 1;
    Py_ssize_t ng = dg + 1;
    SymRat *f_rats = (SymRat *)PyMem_Calloc((size_t)nf, sizeof(SymRat));
    SymRat *g_rats = (SymRat *)PyMem_Calloc((size_t)ng, sizeof(SymRat));
    if (f_rats == NULL || g_rats == NULL) {
        PyMem_Free(f_rats);
        PyMem_Free(g_rats);
        PyErr_NoMemory();
        return -1;
    }
    for (Py_ssize_t i = 0; i < nf; i++) {
        if (!sym_rat_from_obj(PyList_GET_ITEM(f_list, i), rat_tp, &f_rats[i])) {
            goto fallback;
        }
    }
    for (Py_ssize_t i = 0; i < ng; i++) {
        if (!sym_rat_from_obj(PyList_GET_ITEM(g_list, i), rat_tp, &g_rats[i])) {
            goto fallback;
        }
    }

    Py_ssize_t nh = df + dg + 1;
    for (Py_ssize_t i = 0; i < nh; i++) {
        SymRat coeff;
        sym_rat_init_zero(&coeff);
        Py_ssize_t jmin = (i - dg > 0) ? (i - dg) : 0;
        Py_ssize_t jmax = (df < i) ? df : i;
        for (Py_ssize_t j = jmin; j <= jmax; j++) {
            SymRat prod;
            sym_rat_init_zero(&prod);
            if (sym_rat_mul(&f_rats[j], &g_rats[i - j], &prod) < 0 ||
                sym_rat_addsub(&coeff, &prod, 0, &coeff) < 0)
            {
                sym_rat_clear(&prod);
                sym_rat_clear(&coeff);
                goto error;
            }
            sym_rat_clear(&prod);
        }
        PyObject *co_obj = sym_rat_to_obj(&coeff, rat_tp);
        sym_rat_clear(&coeff);
        if (co_obj == NULL) {
            goto error;
        }
        int err = PyList_Append(h_list, co_obj);
        Py_DECREF(co_obj);
        if (err < 0) {
            goto error;
        }
    }

    for (Py_ssize_t i = 0; i < nf; i++) sym_rat_clear(&f_rats[i]);
    for (Py_ssize_t i = 0; i < ng; i++) sym_rat_clear(&g_rats[i]);
    PyMem_Free(f_rats);
    PyMem_Free(g_rats);
    return 1;

fallback:
    for (Py_ssize_t i = 0; i < nf; i++) sym_rat_clear(&f_rats[i]);
    for (Py_ssize_t i = 0; i < ng; i++) sym_rat_clear(&g_rats[i]);
    PyMem_Free(f_rats);
    PyMem_Free(g_rats);
    return 0;

error:
    for (Py_ssize_t i = 0; i < nf; i++) sym_rat_clear(&f_rats[i]);
    for (Py_ssize_t i = 0; i < ng; i++) sym_rat_clear(&g_rats[i]);
    PyMem_Free(f_rats);
    PyMem_Free(g_rats);
    return -1;
}

/* 3. dup_sqr(f, K) — FOR_ITER oparg == 212 */
static int
sym_run_dup_sqr(_PyInterpreterFrame *frame, _PyStackRef iter)
{
    PyObject *f_list = PyStackRef_AsPyObjectBorrow(frame->localsplus[0]);
    PyObject *K_obj = PyStackRef_AsPyObjectBorrow(frame->localsplus[1]);
    PyObject *df_o = PyStackRef_AsPyObjectBorrow(frame->localsplus[2]);
    PyObject *h_list = PyStackRef_AsPyObjectBorrow(frame->localsplus[3]);
    PyObject *iter_o = PyStackRef_AsPyObjectBorrow(iter);

    if (f_list == NULL || K_obj == NULL || df_o == NULL || h_list == NULL ||
        !PyList_CheckExact(f_list) || !PyList_CheckExact(h_list) ||
        PyList_GET_SIZE(h_list) != 0 ||
        Py_TYPE(iter_o) != &PyRangeIter_Type ||
        !_PyLong_CheckExactAndCompact(df_o))
    {
        return 0;
    }
    Py_ssize_t df = (Py_ssize_t)_PyLong_CompactValue((PyLongObject *)df_o);
    if (df < 0 || PyList_GET_SIZE(f_list) != df + 1) {
        return 0;
    }
    PyTypeObject *rat_tp = NULL;
    if (!sym_check_domain_and_sample(K_obj, PyList_GET_ITEM(f_list, 0), &rat_tp)) {
        return 0;
    }

    Py_ssize_t nf = df + 1;
    SymRat *f_rats = (SymRat *)PyMem_Calloc((size_t)nf, sizeof(SymRat));
    if (f_rats == NULL) {
        PyErr_NoMemory();
        return -1;
    }
    for (Py_ssize_t i = 0; i < nf; i++) {
        if (!sym_rat_from_obj(PyList_GET_ITEM(f_list, i), rat_tp, &f_rats[i])) {
            goto fallback;
        }
    }

    Py_ssize_t nh = 2 * df + 1;
    for (Py_ssize_t i = 0; i < nh; i++) {
        SymRat c;
        sym_rat_init_zero(&c);
        Py_ssize_t jmin = (i - df > 0) ? (i - df) : 0;
        Py_ssize_t jmax = (i < df) ? i : df;
        Py_ssize_t n = jmax - jmin + 1;
        jmax = jmin + n / 2 - 1;
        for (Py_ssize_t j = jmin; j <= jmax; j++) {
            SymRat prod;
            sym_rat_init_zero(&prod);
            if (sym_rat_mul(&f_rats[j], &f_rats[i - j], &prod) < 0 ||
                sym_rat_addsub(&c, &prod, 0, &c) < 0)
            {
                sym_rat_clear(&prod);
                sym_rat_clear(&c);
                goto error;
            }
            sym_rat_clear(&prod);
        }
        if (sym_rat_addsub(&c, &c, 0, &c) < 0) {
            sym_rat_clear(&c);
            goto error;
        }
        if (n & 1) {
            SymRat sq;
            sym_rat_init_zero(&sq);
            const SymRat *elem = &f_rats[jmax + 1];
            if (sym_rat_mul(elem, elem, &sq) < 0 ||
                sym_rat_addsub(&c, &sq, 0, &c) < 0)
            {
                sym_rat_clear(&sq);
                sym_rat_clear(&c);
                goto error;
            }
            sym_rat_clear(&sq);
        }
        PyObject *co_obj = sym_rat_to_obj(&c, rat_tp);
        sym_rat_clear(&c);
        if (co_obj == NULL) {
            goto error;
        }
        int err = PyList_Append(h_list, co_obj);
        Py_DECREF(co_obj);
        if (err < 0) {
            goto error;
        }
    }

    for (Py_ssize_t i = 0; i < nf; i++) sym_rat_clear(&f_rats[i]);
    PyMem_Free(f_rats);
    return 1;

fallback:
    for (Py_ssize_t i = 0; i < nf; i++) sym_rat_clear(&f_rats[i]);
    PyMem_Free(f_rats);
    return 0;

error:
    for (Py_ssize_t i = 0; i < nf; i++) sym_rat_clear(&f_rats[i]);
    PyMem_Free(f_rats);
    return -1;
}

/* 4. dup_mul_term(f, c, i, K) / dup_mul_ground(f, c, K) — FOR_ITER oparg == 11 */
static int
sym_run_dup_mul_term(_PyInterpreterFrame *frame, _PyStackRef iter, int cf_idx, int K_idx)
{
    PyObject *f_list = PyStackRef_AsPyObjectBorrow(frame->localsplus[0]);
    PyObject *c_obj = PyStackRef_AsPyObjectBorrow(frame->localsplus[1]);
    PyObject *K_obj = PyStackRef_AsPyObjectBorrow(frame->localsplus[K_idx]);
    PyObject *iter_o = PyStackRef_AsPyObjectBorrow(iter);
    PyObject *out_list = PyStackRef_AsPyObjectBorrow(frame->stackpointer[-3]);

    if (f_list == NULL || c_obj == NULL || K_obj == NULL || out_list == NULL ||
        !PyList_CheckExact(f_list) || iter_o != f_list ||
        !PyList_CheckExact(out_list) || PyList_GET_SIZE(out_list) != 0)
    {
        return 0;
    }
    Py_ssize_t n = PyList_GET_SIZE(f_list);
    if (n == 0) {
        return 0;
    }
    PyTypeObject *rat_tp = NULL;
    if (!sym_check_domain_and_sample(K_obj, c_obj, &rat_tp)) {
        return 0;
    }
    SymRat c_rat;
    sym_rat_init_zero(&c_rat);
    if (!sym_rat_from_obj(c_obj, rat_tp, &c_rat)) {
        return 0;
    }

    PyObject **items = ((PyListObject *)f_list)->ob_item;
    for (Py_ssize_t k = 0; k < n; k++) {
        SymRat fk;
        sym_rat_init_zero(&fk);
        if (!sym_rat_from_obj(items[k], rat_tp, &fk)) {
            sym_rat_clear(&c_rat);
            return 0;
        }
        sym_rat_clear(&fk);
    }

    for (Py_ssize_t k = 0; k < n; k++) {
        SymRat fk, prod;
        sym_rat_init_zero(&fk);
        sym_rat_init_zero(&prod);
        (void)sym_rat_from_obj(items[k], rat_tp, &fk);
        if (sym_rat_mul(&fk, &c_rat, &prod) < 0) {
            sym_rat_clear(&fk);
            sym_rat_clear(&prod);
            sym_rat_clear(&c_rat);
            return -1;
        }
        sym_rat_clear(&fk);
        PyObject *po = sym_rat_to_obj(&prod, rat_tp);
        sym_rat_clear(&prod);
        if (po == NULL) {
            sym_rat_clear(&c_rat);
            return -1;
        }
        int err = PyList_Append(out_list, po);
        Py_DECREF(po);
        if (err < 0) {
            sym_rat_clear(&c_rat);
            return -1;
        }
    }
    sym_rat_clear(&c_rat);

    _PyStackRef old_cf = frame->localsplus[cf_idx];
    frame->localsplus[cf_idx] = PyStackRef_FromPyObjectNew(items[n - 1]);
    PyStackRef_XCLOSE(old_cf);
    return 1;
}

/* 5. dup_sub(f, g, K) / dup_add(f, g, K) — FOR_ITER oparg == 13 */
static int
sym_run_dup_addsub(_PyInterpreterFrame *frame, _PyStackRef iter, int is_sub)
{
    PyObject *f_list = PyStackRef_AsPyObjectBorrow(frame->localsplus[0]);
    PyObject *g_list = PyStackRef_AsPyObjectBorrow(frame->localsplus[1]);
    PyObject *K_obj = PyStackRef_AsPyObjectBorrow(frame->localsplus[2]);
    PyObject *iter_o = PyStackRef_AsPyObjectBorrow(iter);
    PyObject *out_list = PyStackRef_AsPyObjectBorrow(frame->stackpointer[-3]);

    if (f_list == NULL || g_list == NULL || K_obj == NULL || out_list == NULL ||
        !PyList_CheckExact(f_list) || !PyList_CheckExact(g_list) ||
        Py_TYPE(iter_o) != &PyZip_Type ||
        !PyList_CheckExact(out_list) || PyList_GET_SIZE(out_list) != 0)
    {
        return 0;
    }
    Py_ssize_t nf = PyList_GET_SIZE(f_list);
    Py_ssize_t ng = PyList_GET_SIZE(g_list);
    if (nf == 0 || nf != ng) {
        return 0;
    }
    PyTypeObject *rat_tp = NULL;
    if (!sym_check_domain_and_sample(K_obj, PyList_GET_ITEM(f_list, 0), &rat_tp)) {
        return 0;
    }

    PyObject **f_items = ((PyListObject *)f_list)->ob_item;
    PyObject **g_items = ((PyListObject *)g_list)->ob_item;
    for (Py_ssize_t k = 0; k < nf; k++) {
        SymRat fk, gk;
        sym_rat_init_zero(&fk);
        sym_rat_init_zero(&gk);
        if (!sym_rat_from_obj(f_items[k], rat_tp, &fk) ||
            !sym_rat_from_obj(g_items[k], rat_tp, &gk))
        {
            sym_rat_clear(&fk);
            sym_rat_clear(&gk);
            return 0;
        }
        sym_rat_clear(&fk);
        sym_rat_clear(&gk);
    }

    for (Py_ssize_t k = 0; k < nf; k++) {
        SymRat fk, gk, diff;
        sym_rat_init_zero(&fk);
        sym_rat_init_zero(&gk);
        sym_rat_init_zero(&diff);
        (void)sym_rat_from_obj(f_items[k], rat_tp, &fk);
        (void)sym_rat_from_obj(g_items[k], rat_tp, &gk);
        if (sym_rat_addsub(&fk, &gk, is_sub, &diff) < 0) {
            sym_rat_clear(&fk);
            sym_rat_clear(&gk);
            sym_rat_clear(&diff);
            return -1;
        }
        sym_rat_clear(&fk);
        sym_rat_clear(&gk);
        PyObject *do_ = sym_rat_to_obj(&diff, rat_tp);
        sym_rat_clear(&diff);
        if (do_ == NULL) {
            return -1;
        }
        int err = PyList_Append(out_list, do_);
        Py_DECREF(do_);
        if (err < 0) {
            return -1;
        }
    }

    _PyStackRef old_a = frame->localsplus[5];
    frame->localsplus[5] = PyStackRef_FromPyObjectNew(f_items[nf - 1]);
    PyStackRef_XCLOSE(old_a);

    _PyStackRef old_b = frame->localsplus[6];
    frame->localsplus[6] = PyStackRef_FromPyObjectNew(g_items[nf - 1]);
    PyStackRef_XCLOSE(old_b);
    return 1;
}

static int
sym_pack_monom_key(PyObject *tup, Py_ssize_t nvars, int max_exp, uint64_t *out_key)
{
    if (!PyTuple_CheckExact(tup) || PyTuple_GET_SIZE(tup) != nvars) {
        return 0;
    }
    uint64_t key = 0;
    for (Py_ssize_t r = 0; r < nvars; r++) {
        PyObject *er = PyTuple_GET_ITEM(tup, r);
        if (!_PyLong_CheckExactAndCompact(er)) {
            return 0;
        }
        stwodigits v = _PyLong_CompactValue((PyLongObject *)er);
        if (v < 0 || v > max_exp) {
            return 0;
        }
        key |= ((uint64_t)v) << (8 * r);
    }
    *out_key = key;
    return 1;
}

static PyObject *
sym_unpack_monom_key(uint64_t key, Py_ssize_t nvars)
{
    PyObject *tup = PyTuple_New(nvars);
    if (tup == NULL) {
        return NULL;
    }
    for (Py_ssize_t r = 0; r < nvars; r++) {
        uint8_t v = (uint8_t)((key >> (8 * r)) & 0xFF);
        PyObject *io = PyLong_FromLong((long)v);
        if (io == NULL) {
            Py_DECREF(tup);
            return NULL;
        }
        PyTuple_SET_ITEM(tup, r, io);
    }
    return tup;
}

typedef struct {
    uint64_t key;
    uint8_t used;
    SymRat coeff;
} SymMonomBucket;

/* 6. PolyElement.__mul__(p1, p2) — FOR_ITER oparg == 48 */
static int
sym_run_polyelement_mul(_PyInterpreterFrame *frame, _PyStackRef iter)
{
    PyObject *p1_o = PyStackRef_AsPyObjectBorrow(frame->localsplus[0]);
    PyObject *ring_o = PyStackRef_AsPyObjectBorrow(frame->localsplus[2]);
    PyObject *p_out = PyStackRef_AsPyObjectBorrow(frame->localsplus[3]);
    PyObject *zero_o = PyStackRef_AsPyObjectBorrow(frame->localsplus[5]);
    PyObject *p2it_o = PyStackRef_AsPyObjectBorrow(frame->localsplus[7]);
    PyObject *iter_o = PyStackRef_AsPyObjectBorrow(iter);

    if (p1_o == NULL || ring_o == NULL || p_out == NULL ||
        zero_o == NULL || p2it_o == NULL ||
        !PyDict_Check(p1_o) || !PyDict_Check(p_out) ||
        PyDict_GET_SIZE(p_out) != 0 ||
        !PyList_CheckExact(p2it_o) ||
        Py_TYPE(iter_o) != &PyDictIterItem_Type)
    {
        return 0;
    }
    Py_ssize_t m1 = PyDict_GET_SIZE(p1_o);
    Py_ssize_t m2 = PyList_GET_SIZE(p2it_o);
    if (m1 <= 0 || m2 <= 0 || m1 * m2 > 500000) {
        return 0;
    }

    PyTypeObject *rat_tp = NULL;
    if (PyLong_CheckExact(zero_o)) {
        PyObject *dom_o = PyObject_GetAttrString(ring_o, "domain");
        if (dom_o == NULL) {
            PyErr_Clear();
            return 0;
        }
        const char *dname = Py_TYPE(dom_o)->tp_name;
        int ok = (dname != NULL && strcmp(dname, "IntegerRing") == 0);
        Py_DECREF(dom_o);
        if (!ok) {
            return 0;
        }
        rat_tp = NULL;
    }
    else if (sym_check_rational_type(Py_TYPE(zero_o))) {
        rat_tp = Py_TYPE(zero_o);
    }
    else {
        return 0;
    }

    uint64_t *k1 = (uint64_t *)PyMem_Malloc(sizeof(uint64_t) * (size_t)m1);
    SymRat *v1 = (SymRat *)PyMem_Calloc((size_t)m1, sizeof(SymRat));
    uint64_t *k2 = (uint64_t *)PyMem_Malloc(sizeof(uint64_t) * (size_t)m2);
    SymRat *v2 = (SymRat *)PyMem_Calloc((size_t)m2, sizeof(SymRat));
    SymMonomBucket *ht = NULL;
    uint32_t *order_list = NULL;
    size_t ht_cap = 0;

    if (!k1 || !v1 || !k2 || !v2) {
        PyMem_Free(k1);
        PyMem_Free(v1);
        PyMem_Free(k2);
        PyMem_Free(v2);
        PyErr_NoMemory();
        return -1;
    }

    Py_ssize_t nvars = -1;
    Py_ssize_t pos = 0;
    PyObject *exp_o, *val_o;
    Py_ssize_t idx1 = 0;
    while (_PyDict_Next(p1_o, &pos, &exp_o, &val_o, NULL)) {
        if (nvars < 0) {
            if (!PyTuple_CheckExact(exp_o)) {
                goto fallback;
            }
            nvars = PyTuple_GET_SIZE(exp_o);
            if (nvars < 1 || nvars > 8) {
                goto fallback;
            }
        }
        if (!sym_pack_monom_key(exp_o, nvars, 127, &k1[idx1]) ||
            !sym_rat_from_obj(val_o, rat_tp, &v1[idx1]))
        {
            goto fallback;
        }
        idx1++;
    }

    for (Py_ssize_t j = 0; j < m2; j++) {
        PyObject *pair = PyList_GET_ITEM(p2it_o, j);
        if (!PyTuple_CheckExact(pair) || PyTuple_GET_SIZE(pair) != 2) {
            goto fallback;
        }
        if (!sym_pack_monom_key(PyTuple_GET_ITEM(pair, 0), nvars, 127, &k2[j]) ||
            !sym_rat_from_obj(PyTuple_GET_ITEM(pair, 1), rat_tp, &v2[j]))
        {
            goto fallback;
        }
    }

    size_t max_terms = (size_t)m1 * (size_t)m2;
    ht_cap = 16;
    while (ht_cap < max_terms * 2) {
        ht_cap <<= 1;
    }
    ht = (SymMonomBucket *)PyMem_Calloc(ht_cap, sizeof(SymMonomBucket));
    order_list = (uint32_t *)PyMem_Malloc(sizeof(uint32_t) * max_terms);
    if (ht == NULL || order_list == NULL) {
        PyErr_NoMemory();
        goto error;
    }
    size_t mask = ht_cap - 1;
    size_t n_unique = 0;

    for (Py_ssize_t i = 0; i < m1; i++) {
        uint64_t key_i = k1[i];
        const SymRat *vi = &v1[i];
        for (Py_ssize_t j = 0; j < m2; j++) {
            uint64_t key = key_i + k2[j];
            SymRat prod;
            sym_rat_init_zero(&prod);
            if (sym_rat_mul(vi, &v2[j], &prod) < 0) {
                sym_rat_clear(&prod);
                goto error;
            }
            size_t slot = (size_t)((key * 11400714819323198485ULL) >> 16) & mask;
            while (ht[slot].used && ht[slot].key != key) {
                slot = (slot + 1) & mask;
            }
            if (!ht[slot].used) {
                ht[slot].used = 1;
                ht[slot].key = key;
                ht[slot].coeff = prod;
                order_list[n_unique++] = (uint32_t)slot;
            }
            else {
                if (sym_rat_addsub(&ht[slot].coeff, &prod, 0, &ht[slot].coeff) < 0) {
                    sym_rat_clear(&prod);
                    goto error;
                }
                sym_rat_clear(&prod);
            }
        }
    }

    for (size_t u = 0; u < n_unique; u++) {
        SymMonomBucket *b = &ht[order_list[u]];
        if (sym_rat_is_zero(&b->coeff)) {
            continue;
        }
        PyObject *monom_tup = sym_unpack_monom_key(b->key, nvars);
        if (monom_tup == NULL) {
            goto error;
        }
        PyObject *coeff_o = sym_rat_to_obj(&b->coeff, rat_tp);
        if (coeff_o == NULL) {
            Py_DECREF(monom_tup);
            goto error;
        }
        int err = PyDict_SetItem(p_out, monom_tup, coeff_o);
        Py_DECREF(monom_tup);
        Py_DECREF(coeff_o);
        if (err < 0) {
            goto error;
        }
    }

    for (Py_ssize_t i = 0; i < m1; i++) sym_rat_clear(&v1[i]);
    for (Py_ssize_t j = 0; j < m2; j++) sym_rat_clear(&v2[j]);
    for (size_t u = 0; u < n_unique; u++) sym_rat_clear(&ht[order_list[u]].coeff);
    PyMem_Free(k1);
    PyMem_Free(v1);
    PyMem_Free(k2);
    PyMem_Free(v2);
    PyMem_Free(ht);
    PyMem_Free(order_list);
    return 1;

fallback:
    for (Py_ssize_t i = 0; i < m1; i++) sym_rat_clear(&v1[i]);
    for (Py_ssize_t j = 0; j < m2; j++) sym_rat_clear(&v2[j]);
    PyMem_Free(k1);
    PyMem_Free(v1);
    PyMem_Free(k2);
    PyMem_Free(v2);
    PyMem_Free(ht);
    PyMem_Free(order_list);
    return 0;

error:
    for (Py_ssize_t i = 0; i < m1; i++) sym_rat_clear(&v1[i]);
    for (Py_ssize_t j = 0; j < m2; j++) sym_rat_clear(&v2[j]);
    if (ht != NULL) {
        for (size_t s = 0; s < ht_cap; s++) {
            if (ht[s].used) sym_rat_clear(&ht[s].coeff);
        }
    }
    PyMem_Free(k1);
    PyMem_Free(v1);
    PyMem_Free(k2);
    PyMem_Free(v2);
    PyMem_Free(ht);
    PyMem_Free(order_list);
    return -1;
}

/* 7. PolyElement._pow_multinomial(self, n) — FOR_ITER oparg == 128 */
static int
sym_run_polyelement_pow(_PyInterpreterFrame *frame, _PyStackRef iter)
{
    PyObject *self_o = PyStackRef_AsPyObjectBorrow(frame->localsplus[0]);
    PyObject *n_o = PyStackRef_AsPyObjectBorrow(frame->localsplus[1]);
    PyObject *multi_items = PyStackRef_AsPyObjectBorrow(frame->localsplus[2]);
    PyObject *zero_monom = PyStackRef_AsPyObjectBorrow(frame->localsplus[4]);
    PyObject *zero_o = PyStackRef_AsPyObjectBorrow(frame->localsplus[6]);
    PyObject *poly_out = PyStackRef_AsPyObjectBorrow(frame->localsplus[7]);
    PyObject *iter_o = PyStackRef_AsPyObjectBorrow(iter);

    if (self_o == NULL || n_o == NULL || multi_items == NULL ||
        zero_monom == NULL || zero_o == NULL || poly_out == NULL ||
        !PyDict_Check(self_o) || !PyDict_Check(poly_out) ||
        PyDict_GET_SIZE(poly_out) != 0 ||
        !_PyLong_CheckExactAndCompact(n_o) ||
        !PyTuple_CheckExact(zero_monom) ||
        Py_TYPE(multi_items) != &PyDictItems_Type ||
        Py_TYPE(iter_o) != &PyDictIterItem_Type)
    {
        return 0;
    }
    Py_ssize_t n_pow = (Py_ssize_t)_PyLong_CompactValue((PyLongObject *)n_o);
    Py_ssize_t nvars = PyTuple_GET_SIZE(zero_monom);
    Py_ssize_t m_terms = PyDict_GET_SIZE(self_o);
    PyObject *mc_dict = (PyObject *)((_PyDictViewObject *)multi_items)->dv_dict;
    if (n_pow < 1 || n_pow > 32 || nvars < 1 || nvars > 8 || m_terms < 1 ||
        mc_dict == NULL || !PyDict_CheckExact(mc_dict))
    {
        return 0;
    }
    Py_ssize_t n_mc = PyDict_GET_SIZE(mc_dict);
    if (n_mc < 1 || n_mc > 200000) {
        return 0;
    }

    PyTypeObject *rat_tp = NULL;
    if (PyLong_CheckExact(zero_o)) {
        PyObject *ring_o = PyObject_GetAttrString(self_o, "ring");
        if (ring_o == NULL) {
            PyErr_Clear();
            return 0;
        }
        PyObject *dom_o = PyObject_GetAttrString(ring_o, "domain");
        Py_DECREF(ring_o);
        if (dom_o == NULL) {
            PyErr_Clear();
            return 0;
        }
        const char *dname = Py_TYPE(dom_o)->tp_name;
        int ok = (dname != NULL && strcmp(dname, "IntegerRing") == 0);
        Py_DECREF(dom_o);
        if (!ok) {
            return 0;
        }
        rat_tp = NULL;
    }
    else if (sym_check_rational_type(Py_TYPE(zero_o))) {
        rat_tp = Py_TYPE(zero_o);
    }
    else {
        return 0;
    }

    int max_single_exp = (int)(255 / n_pow);
    uint64_t *term_keys = (uint64_t *)PyMem_Malloc(sizeof(uint64_t) * (size_t)m_terms);
    SymRat *term_coeffs = (SymRat *)PyMem_Calloc((size_t)m_terms, sizeof(SymRat));
    SymMonomBucket *ht = NULL;
    uint32_t *order_list = NULL;
    size_t ht_cap = 0;

    if (!term_keys || !term_coeffs) {
        PyMem_Free(term_keys);
        PyMem_Free(term_coeffs);
        PyErr_NoMemory();
        return -1;
    }

    Py_ssize_t pos = 0;
    PyObject *monom_o, *coeff_o;
    Py_ssize_t tidx = 0;
    while (_PyDict_Next(self_o, &pos, &monom_o, &coeff_o, NULL)) {
        if (!sym_pack_monom_key(monom_o, nvars, max_single_exp, &term_keys[tidx]) ||
            !sym_rat_from_obj(coeff_o, rat_tp, &term_coeffs[tidx]))
        {
            goto fallback;
        }
        tidx++;
    }

    /* Verify all multinomial entries up front before mutating poly_out */
    pos = 0;
    PyObject *multinom_o, *mcoeff_o;
    while (_PyDict_Next(mc_dict, &pos, &multinom_o, &mcoeff_o, NULL)) {
        if (!PyTuple_CheckExact(multinom_o) ||
            PyTuple_GET_SIZE(multinom_o) != m_terms ||
            !PyLong_CheckExact(mcoeff_o))
        {
            goto fallback;
        }
        for (Py_ssize_t k = 0; k < m_terms; k++) {
            PyObject *ek = PyTuple_GET_ITEM(multinom_o, k);
            if (!_PyLong_CheckExactAndCompact(ek)) {
                goto fallback;
            }
            stwodigits ev = _PyLong_CompactValue((PyLongObject *)ek);
            if (ev < 0 || ev > n_pow) {
                goto fallback;
            }
        }
    }

    ht_cap = 16;
    while (ht_cap < (size_t)n_mc * 2) {
        ht_cap <<= 1;
    }
    ht = (SymMonomBucket *)PyMem_Calloc(ht_cap, sizeof(SymMonomBucket));
    order_list = (uint32_t *)PyMem_Malloc(sizeof(uint32_t) * (size_t)n_mc);
    if (ht == NULL || order_list == NULL) {
        PyErr_NoMemory();
        goto error;
    }
    size_t mask = ht_cap - 1;
    size_t n_unique = 0;

    pos = 0;
    while (_PyDict_Next(mc_dict, &pos, &multinom_o, &mcoeff_o, NULL)) {
        uint64_t prod_key = 0;
        SymRat prod_coeff;
        sym_rat_init_zero(&prod_coeff);
        if (!sym_rat_from_obj(mcoeff_o, NULL, &prod_coeff)) {
            sym_rat_clear(&prod_coeff);
            goto error;
        }
        for (Py_ssize_t k = 0; k < m_terms; k++) {
            Py_ssize_t exp_v = (Py_ssize_t)_PyLong_CompactValue(
                (PyLongObject *)PyTuple_GET_ITEM(multinom_o, k));
            if (exp_v != 0) {
                prod_key += term_keys[k] * (uint64_t)exp_v;
                SymRat pterm;
                sym_rat_init_zero(&pterm);
                if (sym_rat_pow_uint(&term_coeffs[k], exp_v, &pterm) < 0 ||
                    sym_rat_mul(&prod_coeff, &pterm, &prod_coeff) < 0)
                {
                    sym_rat_clear(&pterm);
                    sym_rat_clear(&prod_coeff);
                    goto error;
                }
                sym_rat_clear(&pterm);
            }
        }
        size_t slot = (size_t)((prod_key * 11400714819323198485ULL) >> 16) & mask;
        while (ht[slot].used && ht[slot].key != prod_key) {
            slot = (slot + 1) & mask;
        }
        if (!ht[slot].used) {
            ht[slot].used = 1;
            ht[slot].key = prod_key;
            ht[slot].coeff = prod_coeff;
            order_list[n_unique++] = (uint32_t)slot;
        }
        else {
            if (sym_rat_addsub(&ht[slot].coeff, &prod_coeff, 0, &ht[slot].coeff) < 0) {
                sym_rat_clear(&prod_coeff);
                goto error;
            }
            sym_rat_clear(&prod_coeff);
        }
    }

    for (size_t u = 0; u < n_unique; u++) {
        SymMonomBucket *b = &ht[order_list[u]];
        if (sym_rat_is_zero(&b->coeff)) {
            continue;
        }
        PyObject *monom_tup = sym_unpack_monom_key(b->key, nvars);
        if (monom_tup == NULL) {
            goto error;
        }
        PyObject *co_o = sym_rat_to_obj(&b->coeff, rat_tp);
        if (co_o == NULL) {
            Py_DECREF(monom_tup);
            goto error;
        }
        int err = PyDict_SetItem(poly_out, monom_tup, co_o);
        Py_DECREF(monom_tup);
        Py_DECREF(co_o);
        if (err < 0) {
            goto error;
        }
    }

    for (Py_ssize_t k = 0; k < m_terms; k++) sym_rat_clear(&term_coeffs[k]);
    for (size_t u = 0; u < n_unique; u++) sym_rat_clear(&ht[order_list[u]].coeff);
    PyMem_Free(term_keys);
    PyMem_Free(term_coeffs);
    PyMem_Free(ht);
    PyMem_Free(order_list);
    return 1;

fallback:
    for (Py_ssize_t k = 0; k < m_terms; k++) sym_rat_clear(&term_coeffs[k]);
    PyMem_Free(term_keys);
    PyMem_Free(term_coeffs);
    PyMem_Free(ht);
    PyMem_Free(order_list);
    return 0;

error:
    for (Py_ssize_t k = 0; k < m_terms; k++) sym_rat_clear(&term_coeffs[k]);
    if (ht != NULL) {
        for (size_t s = 0; s < ht_cap; s++) {
            if (ht[s].used) sym_rat_clear(&ht[s].coeff);
        }
    }
    PyMem_Free(term_keys);
    PyMem_Free(term_coeffs);
    PyMem_Free(ht);
    PyMem_Free(order_list);
    return -1;
}

int
_PyEval_BulkGraphForIter(PyThreadState *tstate, _PyInterpreterFrame *frame,
                         _PyStackRef iter, int oparg)
{
    if (_Py_sym_opt_enabled) {
        if (oparg == 11) {
            PyCodeObject *co = _PyFrame_GetCode(frame);
            if (co->co_argcount == 4 && co->co_nlocals == 5 && Py_SIZE(co) == 75) {
                return sym_run_dup_mul_term(frame, iter, 4, 3);
            }
            if (co->co_argcount == 3 && co->co_nlocals == 4 && Py_SIZE(co) == 50) {
                return sym_run_dup_mul_term(frame, iter, 3, 2);
            }
            return 0;
        }
        if (oparg == 13) {
            PyCodeObject *co = _PyFrame_GetCode(frame);
            if (co->co_argcount == 3 && co->co_nlocals == 9 && Py_SIZE(co) == 209) {
                return sym_run_dup_addsub(frame, iter, 1);
            }
            if (co->co_argcount == 3 && co->co_nlocals == 9 && Py_SIZE(co) == 190) {
                return sym_run_dup_addsub(frame, iter, 0);
            }
            return 0;
        }
        if (oparg == 19) {
            PyCodeObject *co = _PyFrame_GetCode(frame);
            if (co->co_argcount == 3 && co->co_nlocals == 5 && Py_SIZE(co) == 76) {
                return sym_run_dup_eval(frame, iter);
            }
            return 0;
        }
        if (oparg == 48) {
            PyCodeObject *co = _PyFrame_GetCode(frame);
            if (co->co_argcount == 2 && co->co_nlocals == 14 && Py_SIZE(co) == 510) {
                return sym_run_polyelement_mul(frame, iter);
            }
            return 0;
        }
        if (oparg == 119) {
            PyCodeObject *co = _PyFrame_GetCode(frame);
            if (co->co_argcount == 3 && co->co_nlocals == 18 && Py_SIZE(co) == 475) {
                return sym_run_dup_mul(frame, iter);
            }
            return 0;
        }
        if (oparg == 128) {
            PyCodeObject *co = _PyFrame_GetCode(frame);
            if (co->co_argcount == 2 && co->co_nlocals == 15 && Py_SIZE(co) == 288) {
                return sym_run_polyelement_pow(frame, iter);
            }
            return 0;
        }
        if (oparg == 212) {
            PyCodeObject *co = _PyFrame_GetCode(frame);
            if (co->co_argcount == 2 && co->co_nlocals == 11 && Py_SIZE(co) == 275) {
                return sym_run_dup_sqr(frame, iter);
            }
            return 0;
        }
    }
    if (!_Py_graph_opt_enabled) {
        return 0;
    }
    if (oparg == 42) {
        PyCodeObject *co = _PyFrame_GetCode(frame);
        if (co->co_argcount == 2 && co->co_nlocals == 15 && Py_SIZE(co) == 325) {
            return graph_run_triangles(frame);
        }
        return 0;
    }
    if (oparg == 82) {
        PyObject *iter_o = PyStackRef_AsPyObjectBorrow(iter);
        if (PyList_CheckExact(iter_o)) {
            return _PyEval_BulkGraphListIter(tstate, frame, iter_o);
        }
        return 0;
    }
    if (oparg == 230) {
        return _PyEval_BulkGraphVirtualIter(tstate, frame, oparg);
    }
    if (oparg == 272) {
        PyObject *iter_o = PyStackRef_AsPyObjectBorrow(iter);
        if (Py_TYPE(iter_o) == &PyRangeIter_Type) {
            return _PyEval_BulkGraphRangeIter(tstate, (_PyRangeIterObject *)iter_o, frame, oparg);
        }
        return 0;
    }
    return 0;
}

_PyStackRef
_PyCompactLong_BitwiseInPlace_Stencil(
    _PyStackRef *pleft, _PyStackRef *pright,
    PyLongObject *a, PyLongObject *b, int oparg,
    uint64_t operand0, _PyInterpreterFrame *frame)
{
    return _PyCompactLong_BitwiseInPlace_Impl(pleft, pright, a, b, oparg, operand0, frame);
}

_PyStackRef
_PyEval_BinaryOpExtendFast_Stencil(
    void *d_v, _PyStackRef *pleft, _PyStackRef *pright,
    PyObject *left_o, PyObject *right_o, int oparg)
{
    return _PyEval_BinaryOpExtendFast(
        (_PyBinaryOpSpecializationDescr *)d_v, pleft, pright, left_o, right_o, oparg);
}

_PyStackRef
_PyEval_BinaryOpInPlace_Stencil(
    _PyStackRef *plhs, _PyStackRef *prhs,
    PyObject *lhs_o, PyObject *rhs_o, int oparg)
{
    return _PyEval_BinaryOpInPlace(plhs, prhs, lhs_o, rhs_o, oparg);
}
