// Macros and other things needed by ceval.c, and bytecodes.c

/* Computed GOTOs, or
       the-optimization-commonly-but-improperly-known-as-"threaded code"
   using gcc's labels-as-values extension
   (http://gcc.gnu.org/onlinedocs/gcc/Labels-as-Values.html).

   The traditional bytecode evaluation loop uses a "switch" statement, which
   decent compilers will optimize as a single indirect branch instruction
   combined with a lookup table of jump addresses. However, since the
   indirect jump instruction is shared by all opcodes, the CPU will have a
   hard time making the right prediction for where to jump next (actually,
   it will be always wrong except in the uncommon case of a sequence of
   several identical opcodes).

   "Threaded code" in contrast, uses an explicit jump table and an explicit
   indirect jump instruction at the end of each opcode. Since the jump
   instruction is at a different address for each opcode, the CPU will make a
   separate prediction for each of these instructions, which is equivalent to
   predicting the second opcode of each opcode pair. These predictions have
   a much better chance to turn out valid, especially in small bytecode loops.

   A mispredicted branch on a modern CPU flushes the whole pipeline and
   can cost several CPU cycles (depending on the pipeline depth),
   and potentially many more instructions (depending on the pipeline width).
   A correctly predicted branch, however, is nearly free.

   At the time of this writing, the "threaded code" version is up to 15-20%
   faster than the normal "switch" version, depending on the compiler and the
   CPU architecture.

   NOTE: care must be taken that the compiler doesn't try to "optimize" the
   indirect jumps by sharing them between all opcodes. Such optimizations
   can be disabled on gcc by using the -fno-gcse flag (or possibly
   -fno-crossjumping).
*/

/* Use macros rather than inline functions, to make it as clear as possible
 * to the C compiler that the tracing check is a simple test then branch.
 * We want to be sure that the compiler knows this before it generates
 * the CFG.
 */

#ifdef WITH_DTRACE
#define OR_DTRACE_LINE | (PyDTrace_LINE_ENABLED() ? 255 : 0)
#else
#define OR_DTRACE_LINE
#endif

#ifdef HAVE_COMPUTED_GOTOS
    #ifndef USE_COMPUTED_GOTOS
    #define USE_COMPUTED_GOTOS 1
    #endif
#else
    #if defined(USE_COMPUTED_GOTOS) && USE_COMPUTED_GOTOS
    #error "Computed gotos are not supported on this compiler."
    #endif
    #undef USE_COMPUTED_GOTOS
    #define USE_COMPUTED_GOTOS 0
#endif

#ifdef Py_STATS
#define INSTRUCTION_STATS(op) \
    do { \
        PyStats *s = _PyStats_GET(); \
        OPCODE_EXE_INC(op); \
        if (s) s->opcode_stats[lastopcode].pair_count[op]++; \
        lastopcode = op; \
    } while (0)
#else
#define INSTRUCTION_STATS(op) ((void)0)
#endif

#ifdef Py_STATS
#   define TAIL_CALL_PARAMS _PyInterpreterFrame *frame, _PyStackRef *stack_pointer, PyThreadState *tstate, _Py_CODEUNIT *next_instr, const void *instruction_funcptr_table, int oparg, int lastopcode
#   define TAIL_CALL_ARGS frame, stack_pointer, tstate, next_instr, instruction_funcptr_table, oparg, lastopcode
#else
#   define TAIL_CALL_PARAMS _PyInterpreterFrame *frame, _PyStackRef *stack_pointer, PyThreadState *tstate, _Py_CODEUNIT *next_instr, const void *instruction_funcptr_table, int oparg
#   define TAIL_CALL_ARGS frame, stack_pointer, tstate, next_instr, instruction_funcptr_table, oparg
#endif

#if _Py_TAIL_CALL_INTERP
#   if defined(__clang__) || defined(__GNUC__)
#       if !_Py__has_attribute(preserve_none) || !_Py__has_attribute(musttail)
#           error "This compiler does not have support for efficient tail calling."
#       endif
#   elif defined(_MSC_VER) && (_MSC_VER < 1950)
#       error "You need at least VS 2026 / PlatformToolset v145 for tail calling."
#   endif
#   if defined(_MSC_VER) && !defined(__clang__)
#      define Py_MUSTTAIL [[msvc::musttail]]
#      define Py_PRESERVE_NONE_CC __preserve_none
#   else
#       define Py_MUSTTAIL __attribute__((musttail))
#       define Py_PRESERVE_NONE_CC __attribute__((preserve_none))
#   endif
    typedef PyObject *(Py_PRESERVE_NONE_CC *py_tail_call_funcptr)(TAIL_CALL_PARAMS);

#   define DISPATCH_TABLE_VAR instruction_funcptr_table
#   define DISPATCH_TABLE instruction_funcptr_handler_table
#   define TRACING_DISPATCH_TABLE instruction_funcptr_tracing_table
#   define TARGET(op) Py_NO_INLINE PyObject *Py_PRESERVE_NONE_CC _TAIL_CALL_##op(TAIL_CALL_PARAMS)

#   define DISPATCH_GOTO() \
        do { \
            Py_MUSTTAIL return (((py_tail_call_funcptr *)instruction_funcptr_table)[opcode])(TAIL_CALL_ARGS); \
        } while (0)
#   define DISPATCH_GOTO_NON_TRACING() \
        do { \
            Py_MUSTTAIL return (((py_tail_call_funcptr *)DISPATCH_TABLE)[opcode])(TAIL_CALL_ARGS); \
        } while (0)
#   define JUMP_TO_LABEL(name) \
        do { \
            Py_MUSTTAIL return (_TAIL_CALL_##name)(TAIL_CALL_ARGS); \
        } while (0)
#   ifdef Py_STATS
#       define JUMP_TO_PREDICTED(name) \
            do { \
                Py_MUSTTAIL return (_TAIL_CALL_##name)(frame, stack_pointer, tstate, this_instr, instruction_funcptr_table, oparg, lastopcode); \
            } while (0)
#   else
#       define JUMP_TO_PREDICTED(name) \
            do { \
                Py_MUSTTAIL return (_TAIL_CALL_##name)(frame, stack_pointer, tstate, this_instr, instruction_funcptr_table, oparg); \
            } while (0)
#   endif
#    define LABEL(name) TARGET(name)
#elif USE_COMPUTED_GOTOS
#  define DISPATCH_TABLE_VAR opcode_targets
#  define DISPATCH_TABLE opcode_targets_table
#  define TRACING_DISPATCH_TABLE opcode_tracing_targets_table
#  define TARGET(op) TARGET_##op:
#  define DISPATCH_GOTO() goto *opcode_targets[opcode]
#  define DISPATCH_GOTO_NON_TRACING() goto *DISPATCH_TABLE[opcode];
#  define JUMP_TO_LABEL(name) goto name;
#  define JUMP_TO_PREDICTED(name) goto PREDICTED_##name;
#  define LABEL(name) name:
#else
#  define TARGET(op) case op: TARGET_##op:
#  define DISPATCH_GOTO() dispatch_code = opcode | tracing_mode ; goto dispatch_opcode
#  define DISPATCH_GOTO_NON_TRACING() dispatch_code = opcode; goto dispatch_opcode
#  define JUMP_TO_LABEL(name) goto name;
#  define JUMP_TO_PREDICTED(name) goto PREDICTED_##name;
#  define LABEL(name) name:
#endif

#if (_Py_TAIL_CALL_INTERP || USE_COMPUTED_GOTOS) && _Py_TIER2
#  define IS_JIT_TRACING() (DISPATCH_TABLE_VAR == TRACING_DISPATCH_TABLE)
#  define ENTER_TRACING() \
    DISPATCH_TABLE_VAR = TRACING_DISPATCH_TABLE;
#  define LEAVE_TRACING() \
    DISPATCH_TABLE_VAR = DISPATCH_TABLE;
#else
#  define IS_JIT_TRACING() (tracing_mode != 0)
#  define ENTER_TRACING() tracing_mode = 255
#  define LEAVE_TRACING() tracing_mode = 0
#endif

#if _Py_TIER2
#define STOP_TRACING() \
    do { \
        if (IS_JIT_TRACING()) { \
            LEAVE_TRACING(); \
            _PyJit_FinalizeTracing(tstate, 0); \
        } \
    } while (0);
#else
#define STOP_TRACING() ((void)(0));
#endif

/* PRE_DISPATCH_GOTO() does lltrace if enabled. Normally a no-op */
#ifdef Py_DEBUG
#define PRE_DISPATCH_GOTO() if (frame->lltrace >= 5) { \
    lltrace_instruction(frame, stack_pointer, next_instr, opcode, oparg); }
#else
#define PRE_DISPATCH_GOTO() ((void)0)
#endif

#ifdef Py_DEBUG
#define LLTRACE_RESUME_FRAME() \
do { \
    _PyFrame_SetStackPointer(frame, stack_pointer); \
    int lltrace = maybe_lltrace_resume_frame(frame, GLOBALS()); \
    stack_pointer = _PyFrame_GetStackPointer(frame); \
    frame->lltrace = lltrace; \
} while (0)
#else
#define LLTRACE_RESUME_FRAME() ((void)0)
#endif

#ifdef Py_GIL_DISABLED
#define QSBR_QUIESCENT_STATE(tstate) _Py_qsbr_quiescent_state(((_PyThreadStateImpl *)tstate)->qsbr)
#else
#define QSBR_QUIESCENT_STATE(tstate)
#endif


/* Do interpreter dispatch accounting for tracing and instrumentation */
#define DISPATCH() \
    { \
        _PyFrame_StackAssertInvalid(frame); \
        NEXTOPARG(); \
        PRE_DISPATCH_GOTO(); \
        DISPATCH_GOTO(); \
    }

#define DISPATCH_NON_TRACING() \
    { \
        _PyFrame_StackAssertInvalid(frame); \
        NEXTOPARG(); \
        PRE_DISPATCH_GOTO(); \
        DISPATCH_GOTO_NON_TRACING(); \
    }

#define DISPATCH_SAME_OPARG() \
    { \
        opcode = next_instr->op.code; \
        PRE_DISPATCH_GOTO(); \
        DISPATCH_GOTO_NON_TRACING(); \
    }

#define DISPATCH_INLINED(NEW_FRAME)                              \
    do {                                                         \
        assert(!IS_PEP523_HOOKED(tstate));                       \
        _PyFrame_SetStackPointer(frame, stack_pointer);          \
        _PyFrame_StackPointerValidate(frame);                    \
        assert((NEW_FRAME)->previous == frame);                  \
        frame = tstate->current_frame = (NEW_FRAME);             \
        CALL_STAT_INC(inlined_py_calls);                         \
        JUMP_TO_LABEL(start_frame);                              \
    } while (0)

/* Tuple access macros */

#ifndef Py_DEBUG
#define GETITEM(v, i) PyTuple_GET_ITEM((v), (i))
#else
static inline PyObject *
GETITEM(PyObject *v, Py_ssize_t i) {
    assert(PyTuple_Check(v));
    assert(i >= 0);
    assert(i < PyTuple_GET_SIZE(v));
    return PyTuple_GET_ITEM(v, i);
}
#endif

/* Code access macros */

/* The integer overflow is checked by an assertion below. */
#define INSTR_OFFSET() ((int)(next_instr - _PyFrame_GetBytecode(frame)))
#define NEXTOPARG()  do { \
        _Py_CODEUNIT word  = {.cache = FT_ATOMIC_LOAD_UINT16_RELAXED(*(uint16_t*)next_instr)}; \
        opcode = word.op.code; \
        oparg = word.op.arg; \
    } while (0)

/* JUMPBY makes the generator identify the instruction as a jump. SKIP_OVER is
 * for advancing to the next instruction, taking into account cache entries
 * and skipped instructions.
 */
#define JUMPBY(x)       (next_instr += (x))
#define SKIP_OVER(x)    (next_instr += (x))

#define STACK_LEVEL()     ((int)(stack_pointer - _PyFrame_Stackbase(frame)))
#define STACK_SIZE()      (_PyFrame_GetCode(frame)->co_stacksize)

#define WITHIN_STACK_BOUNDS() \
   (frame->owner == FRAME_OWNED_BY_INTERPRETER || (STACK_LEVEL() >= 0 && STACK_LEVEL() <= STACK_SIZE()))

#if defined(Py_DEBUG) && !defined(_Py_JIT)
// This allows temporary stack "overflows", provided it's all in the cache at any point of time.
#define ASSERT_WITHIN_STACK_BOUNDS_IGNORING_CACHE(F, L) \
   assert(frame->owner == FRAME_OWNED_BY_INTERPRETER || (STACK_LEVEL() >= 0 && (STACK_LEVEL()) <= STACK_SIZE()))
#else
#define ASSERT_WITHIN_STACK_BOUNDS_IGNORING_CACHE ASSERT_WITHIN_STACK_BOUNDS
#endif

/* Data access macros */
#define FRAME_CO_CONSTS (_PyFrame_GetCode(frame)->co_consts)
#define FRAME_CO_NAMES  (_PyFrame_GetCode(frame)->co_names)

/* Local variable macros */

#define LOCALS_ARRAY    (frame->localsplus)
#define GETLOCAL(i)     (frame->localsplus[i])


#ifdef Py_STATS
#define UPDATE_MISS_STATS(INSTNAME)                              \
    do {                                                         \
        STAT_INC(opcode, miss);                                  \
        STAT_INC((INSTNAME), miss);                              \
        /* The counter is always the first cache entry: */       \
        if (ADAPTIVE_COUNTER_TRIGGERS(next_instr->cache)) {      \
            STAT_INC((INSTNAME), deopt);                         \
        }                                                        \
    } while (0)
#else
#define UPDATE_MISS_STATS(INSTNAME) ((void)0)
#endif


// Try to lock an object in the free threading build, if it's not already
// locked. Use with a DEOPT_IF() to deopt if the object is already locked.
// These are no-ops in the default GIL build. The general pattern is:
//
// DEOPT_IF(!LOCK_OBJECT(op));
// if (/* condition fails */) {
//     UNLOCK_OBJECT(op);
//     DEOPT_IF(true);
//  }
//  ...
//  UNLOCK_OBJECT(op);
//
// NOTE: The object must be unlocked on every exit code path and you should
// avoid any potentially escaping calls (like PyStackRef_CLOSE) while the
// object is locked.
#ifdef Py_GIL_DISABLED
#  define IS_UNSHARED_LOCAL_OBJECT(op) \
    _PyObject_IsUnsharedLocal(_PyObject_CAST(op))
#  define LOCK_SHARED_OBJECT(op) \
    PyMutex_LockFast(&(_PyObject_CAST(op))->ob_mutex)
#  define UNLOCK_SHARED_OBJECT(op) \
    PyMutex_Unlock(&(_PyObject_CAST(op))->ob_mutex)
#  define LOCK_OBJECT(op) \
    (_PyObject_IsUnsharedLocal(_PyObject_CAST(op)) || \
     PyMutex_LockFast(&(_PyObject_CAST(op))->ob_mutex))
#  define UNLOCK_OBJECT(op) \
    do { \
        PyObject *_op = _PyObject_CAST(op); \
        if (PyMutex_IsLocked(&_op->ob_mutex)) { \
            PyMutex_Unlock(&_op->ob_mutex); \
        } \
    } while (0)
#else
#  define IS_UNSHARED_LOCAL_OBJECT(op) (1)
#  define LOCK_SHARED_OBJECT(op) (1)
#  define UNLOCK_SHARED_OBJECT(op) ((void)0)
#  define LOCK_OBJECT(op) (1)
#  define UNLOCK_OBJECT(op) ((void)0)
#endif

#define GLOBALS() frame->f_globals
#define BUILTINS() frame->f_builtins
#define LOCALS() frame->f_locals
#define CONSTS() _PyFrame_GetCode(frame)->co_consts
#define NAMES() _PyFrame_GetCode(frame)->co_names

#if defined(WITH_DTRACE) && !defined(Py_BUILD_CORE_MODULE)
static void dtrace_function_entry(_PyInterpreterFrame *);
static void dtrace_function_return(_PyInterpreterFrame *);

#define DTRACE_FUNCTION_ENTRY()  \
    if (PyDTrace_FUNCTION_ENTRY_ENABLED()) { \
        dtrace_function_entry(frame); \
    }

#define DTRACE_FUNCTION_RETURN() \
    if (PyDTrace_FUNCTION_RETURN_ENABLED()) { \
        dtrace_function_return(frame); \
    }
#else
#define DTRACE_FUNCTION_ENTRY() ((void)0)
#define DTRACE_FUNCTION_RETURN() ((void)0)
#endif

/* This takes a uint16_t instead of a _Py_BackoffCounter,
 * because it is used directly on the cache entry in generated code,
 * which is always an integral type. */
// Force re-specialization when tracing a side exit to get good side exits.
#define ADAPTIVE_COUNTER_TRIGGERS(COUNTER) \
    backoff_counter_triggers(forge_backoff_counter((COUNTER)))

#ifdef Py_GIL_DISABLED
/* Counters are unreachable when thread-local bytecode is disabled,
 * so there is no need to update them. */
#define ADVANCE_ADAPTIVE_COUNTER(COUNTER) \
    do { \
        _Py_BackoffCounter cnt = (COUNTER); \
        if (!backoff_counter_is_unreachable(cnt)) { \
            (COUNTER) = advance_backoff_counter(cnt); \
        } \
    } while (0);

#define PAUSE_ADAPTIVE_COUNTER(COUNTER) \
    do { \
        _Py_BackoffCounter cnt = (COUNTER); \
        if (!backoff_counter_is_unreachable(cnt)) { \
            (COUNTER) = pause_backoff_counter(cnt); \
        } \
    } while (0);
#else
#define ADVANCE_ADAPTIVE_COUNTER(COUNTER) \
    do { \
        (COUNTER) = advance_backoff_counter((COUNTER)); \
    } while (0);

#define PAUSE_ADAPTIVE_COUNTER(COUNTER) \
    do { \
        (COUNTER) = pause_backoff_counter((COUNTER)); \
    } while (0);
#endif

#ifdef ENABLE_SPECIALIZATION
/* Multiple threads may execute these concurrently if thread-local bytecode is
 * disabled and they all execute the main copy of the bytecode. Specialization
 * is disabled in that case so the value is unused, but the RMW cycle should be
 * free of data races.
 */
#define RECORD_BRANCH_TAKEN(bitset, flag) \
    FT_ATOMIC_STORE_UINT16_RELAXED(       \
        bitset, (FT_ATOMIC_LOAD_UINT16_RELAXED(bitset) << 1) | (flag))
#else
#define RECORD_BRANCH_TAKEN(bitset, flag)
#endif

#define UNBOUNDLOCAL_ERROR_MSG \
    "cannot access local variable '%s' where it is not associated with a value"
#define UNBOUNDFREE_ERROR_MSG \
    "cannot access free variable '%s' where it is not associated with a value" \
    " in enclosing scope"
#define NAME_ERROR_MSG "name '%.200s' is not defined"

// If a trace function sets a new f_lineno and
// *then* raises, we use the destination when searching
// for an exception handler, displaying the traceback, and so on
#define INSTRUMENTED_JUMP(src, dest, event) \
do { \
    _Py_CODEUNIT *_dest = (dest); \
    if (tstate->tracing) {\
        next_instr = _dest; \
    } else { \
        _PyFrame_SetStackPointer(frame, stack_pointer); \
        next_instr = _Py_call_instrumentation_jump(this_instr, tstate, event, frame, src, _dest); \
        stack_pointer = _PyFrame_GetStackPointer(frame); \
        if (next_instr == NULL) { \
            next_instr = _dest + 1; \
            JUMP_TO_LABEL(error); \
        } \
    } \
} while (0);


static inline int _Py_EnterRecursivePy(PyThreadState *tstate) {
    return (tstate->py_recursion_remaining-- <= 0) &&
        _Py_CheckRecursiveCallPy(tstate);
}

static inline void _Py_LeaveRecursiveCallPy(PyThreadState *tstate)  {
    tstate->py_recursion_remaining++;
}

/* Implementation of "macros" that modify the instruction pointer,
 * stack pointer, or frame pointer.
 * These need to treated differently by tier 1 and 2.
 * The Tier 1 version is here; Tier 2 is inlined in ceval.c. */

#define LOAD_IP(OFFSET) do { \
        next_instr = frame->instr_ptr + (OFFSET); \
    } while (0)

/* There's no STORE_IP(), it's inlined by the code generator. */

#define LOAD_SP() \
stack_pointer = _PyFrame_GetStackPointer(frame)

#define SAVE_SP() \
_PyFrame_SetStackPointer(frame, stack_pointer)

/* Tier-switching macros. */

#define TIER1_TO_TIER2(EXECUTOR)                        \
do {                                                   \
    OPT_STAT_INC(traces_executed);                     \
    next_instr = _Py_jit_entry((EXECUTOR), frame, stack_pointer, tstate); \
    frame = tstate->current_frame;                     \
    stack_pointer = _PyFrame_GetStackPointer(frame);   \
    int keep_tracing_bit = (uintptr_t)next_instr & 1;   \
    next_instr = (_Py_CODEUNIT *)(((uintptr_t)next_instr) & (~1)); \
    if (next_instr == NULL) {                          \
        /* gh-140104: The exception handler expects frame->instr_ptr
            to after this_instr, not this_instr! */ \
        next_instr = frame->instr_ptr + 1;                 \
        JUMP_TO_LABEL(error);                          \
    }                                                  \
    if (keep_tracing_bit) { \
        assert(uop_buffer_length(&((_PyThreadStateImpl *)tstate)->jit_tracer_state->code_buffer)); \
        ENTER_TRACING(); \
        DISPATCH_NON_TRACING(); \
    } \
    DISPATCH();                                        \
} while (0)

#define TIER2_TO_TIER2(EXECUTOR) \
do {                                                   \
    OPT_STAT_INC(traces_executed);                     \
    current_executor = (EXECUTOR);                     \
    goto tier2_start;                                  \
} while (0)

#define GOTO_TIER_ONE_SETUP \
    tstate->current_executor = NULL;                              \
    OPT_HIST(trace_uop_execution_counter, trace_run_length_hist); \
    _PyFrame_SetStackPointer(frame, stack_pointer);

#define GOTO_TIER_ONE(TARGET) \
    do \
    { \
        GOTO_TIER_ONE_SETUP \
        return (_Py_CODEUNIT *)(TARGET); \
    } while (0)

#define GOTO_TIER_ONE_CONTINUE_TRACING(TARGET) \
    do \
    { \
        GOTO_TIER_ONE_SETUP \
        return (_Py_CODEUNIT *)(((uintptr_t)(TARGET))| 1); \
    } while (0)

#define CURRENT_OPARG()    (next_uop[-1].oparg)
#define CURRENT_OPERAND0_64() (next_uop[-1].operand0)
#define CURRENT_OPERAND1_64() (next_uop[-1].operand1)
#define CURRENT_OPERAND0_32() (next_uop[-1].operand0)
#define CURRENT_OPERAND1_32() (next_uop[-1].operand1)
#define CURRENT_OPERAND0_16() (next_uop[-1].operand0)
#define CURRENT_OPERAND1_16() (next_uop[-1].operand1)
#define CURRENT_TARGET()   (next_uop[-1].target)

#define JUMP_TO_JUMP_TARGET() goto jump_to_jump_target
#define JUMP_TO_ERROR() goto jump_to_error_target

/* Stackref macros */

/* How much scratch space to give stackref to PyObject* conversion. */
#define MAX_STACKREF_SCRATCH 10

#define STACKREFS_TO_PYOBJECTS(ARGS, ARG_COUNT, NAME) \
    /* +1 because vectorcall might use -1 to write self */ \
    PyObject *NAME##_temp[MAX_STACKREF_SCRATCH+1]; \
    PyObject **NAME = _PyObjectArray_FromStackRefArray(ARGS, ARG_COUNT, NAME##_temp);

#define STACKREFS_TO_PYOBJECTS_CLEANUP(NAME) \
    /* +1 because we +1 previously */ \
    _PyObjectArray_Free(NAME - 1, NAME##_temp);

#define CONVERSION_FAILED(NAME) ((NAME) == NULL)

#if defined(Py_DEBUG) && !defined(_Py_JIT)
#define SET_CURRENT_CACHED_VALUES(N) current_cached_values = (N)
#define CHECK_CURRENT_CACHED_VALUES(N) assert(current_cached_values == (N))
#else
#define SET_CURRENT_CACHED_VALUES(N) ((void)0)
#define CHECK_CURRENT_CACHED_VALUES(N) ((void)0)
#endif

#define IS_PEP523_HOOKED(tstate) (tstate->interp->eval_frame != NULL)

static inline Py_ALWAYS_INLINE int
check_periodics(PyThreadState *tstate) {
    _Py_CHECK_EMSCRIPTEN_SIGNALS_PERIODICALLY();
    QSBR_QUIESCENT_STATE(tstate);
    if (_Py_atomic_load_uintptr_relaxed(&tstate->eval_breaker) & _PY_EVAL_EVENTS_MASK) {
        return _Py_HandlePending(tstate);
    }
    return 0;
}

static inline Py_ALWAYS_INLINE int
check_periodics_at_end(PyThreadState *tstate, _PyInterpreterFrame *frame) {
    _Py_CHECK_EMSCRIPTEN_SIGNALS_PERIODICALLY();
    QSBR_QUIESCENT_STATE(tstate);
    if (_Py_atomic_load_uintptr_relaxed(&tstate->eval_breaker) & _PY_EVAL_EVENTS_MASK) {
        // Do not handle pending interrupts if the previous instruction was LOAD_SPECIAL
        // This may also not handle interrupts if a cache looks like LOAD_SPECIAL,
        // but this is benign as we won't skip periodic checks indefinitely.
        if (frame->instr_ptr[-1].op.code == LOAD_SPECIAL) {
            return 0;
        }
        return _Py_HandlePending(tstate);
    }
    return 0;
}

// Mark the generator as executing. Returns true if the state was changed,
// false if it was already executing or finished.
static inline bool
gen_try_set_executing(PyGenObject *gen)
{
#ifdef Py_GIL_DISABLED
    if (!_PyObject_IsUnsharedLocal((PyObject *)gen)) {
        int8_t frame_state = _Py_atomic_load_int8_relaxed(&gen->gi_frame_state);
        while (frame_state < FRAME_SUSPENDED_YIELD_FROM_LOCKED) {
            if (_Py_atomic_compare_exchange_int8(&gen->gi_frame_state,
                                                 &frame_state,
                                                 FRAME_EXECUTING)) {
                return true;
            }
        }
        // NB: We return false for FRAME_SUSPENDED_YIELD_FROM_LOCKED as well.
        // That case is rare enough that we can just handle it in the deopt.
        return false;
    }
#endif
    // Use faster non-atomic modifications in the GIL-enabled build and when
    // the object is unshared thread-local in the free-threaded build.
    if (gen->gi_frame_state < FRAME_EXECUTING) {
        assert(gen->gi_frame_state != FRAME_SUSPENDED_YIELD_FROM_LOCKED);
        gen->gi_frame_state = FRAME_EXECUTING;
        return true;
    }
    return false;
}

// Macro for inplace float binary ops (tier 2 only).
// Mutates the uniquely-referenced (or single-slot attribute) TARGET operand in place.
// TARGET must be either left or right.
static inline int
_PyObject_IsInplaceFloatTarget(PyObject *ob)
{
#if !defined(Py_GIL_DISABLED)
    return Py_REFCNT(ob) <= 2;
#else
    return (_Py_IsOwnedByCurrentThread(ob) &&
            _Py_atomic_load_uint32_relaxed(&ob->ob_ref_local) <= 2 &&
            _Py_atomic_load_ssize_relaxed(&ob->ob_ref_shared) == 0);
#endif
}

#define FLOAT_INPLACE_OP(left, right, TARGET, OP)                        \
    do {                                                                 \
        PyObject *left_o = PyStackRef_AsPyObjectBorrow(left);            \
        PyObject *right_o = PyStackRef_AsPyObjectBorrow(right);          \
        assert(PyFloat_CheckExact(left_o));                              \
        assert(PyFloat_CheckExact(right_o));                             \
        assert(_PyObject_IsInplaceFloatTarget(                           \
            PyStackRef_AsPyObjectBorrow(TARGET)));                       \
        STAT_INC(BINARY_OP, hit);                                        \
        double _dres =                                                   \
            ((PyFloatObject *)left_o)->ob_fval                           \
            OP ((PyFloatObject *)right_o)->ob_fval;                      \
        ((PyFloatObject *)PyStackRef_AsPyObjectBorrow(TARGET))           \
            ->ob_fval = _dres;                                           \
    } while (0)

// Inplace float true division. Sets _divop_err to 1 on zero division.
// Caller must check _divop_err and call ERROR_NO_POP() if set.
#define FLOAT_INPLACE_DIVOP(left, right, TARGET)                         \
    int _divop_err = 0;                                                  \
    do {                                                                 \
        PyObject *left_o = PyStackRef_AsPyObjectBorrow(left);            \
        PyObject *right_o = PyStackRef_AsPyObjectBorrow(right);          \
        assert(PyFloat_CheckExact(left_o));                              \
        assert(PyFloat_CheckExact(right_o));                             \
        assert(_PyObject_IsInplaceFloatTarget(                           \
            PyStackRef_AsPyObjectBorrow(TARGET)));                       \
        STAT_INC(BINARY_OP, hit);                                        \
        double _divisor = ((PyFloatObject *)right_o)->ob_fval;           \
        if (_divisor == 0.0) {                                           \
            PyErr_SetString(PyExc_ZeroDivisionError,                     \
                            "float division by zero");                   \
            _divop_err = 1;                                              \
            break;                                                       \
        }                                                                \
        double _dres = ((PyFloatObject *)left_o)->ob_fval / _divisor;    \
        ((PyFloatObject *)PyStackRef_AsPyObjectBorrow(TARGET))           \
            ->ob_fval = _dres;                                           \
    } while (0)

// Inplace compact int operation. TARGET is expected to be uniquely
// referenced at the optimizer level, but at runtime it may be a
// cached small int singleton. We check _Py_IsImmortal on TARGET
// to decide whether inplace mutation is safe.
//
// After the macro, _int_inplace_res holds the result (may be NULL
// on allocation failure). On success, TARGET was mutated in place
// and _int_inplace_res is a DUP'd reference to it. On fallback
// (small int target, small int result, or overflow), _int_inplace_res
// is from FUNC (_PyCompactLong_Add etc.).
// FUNC is the fallback function (_PyCompactLong_Add etc.)
#if PYLONG_BITS_IN_DIGIT == 30 && defined(__SIZEOF_INT128__)
#define INT_INPLACE_OP(left, right, TARGET, OP, FUNC)                    \
    _PyStackRef _int_inplace_res = FUNC##InPlace(                        \
        &(left), &(right),                                               \
        (PyLongObject *)PyStackRef_AsPyObjectBorrow(left),               \
        (PyLongObject *)PyStackRef_AsPyObjectBorrow(right));
#else
#define INT_INPLACE_OP(left, right, TARGET, OP, FUNC)                    \
    _PyStackRef _int_inplace_res = PyStackRef_NULL;                      \
    do {                                                                 \
        PyObject *target_o = PyStackRef_AsPyObjectBorrow(TARGET);        \
        if (_Py_IsImmortal(target_o)) {                                  \
            break;                                                       \
        }                                                                \
        assert(_PyObject_IsUniquelyReferenced(target_o));                \
        Py_ssize_t left_val = _PyLong_CompactValue(                      \
            (PyLongObject *)PyStackRef_AsPyObjectBorrow(left));          \
        Py_ssize_t right_val = _PyLong_CompactValue(                     \
            (PyLongObject *)PyStackRef_AsPyObjectBorrow(right));         \
        Py_ssize_t result = left_val OP right_val;                       \
        if (!_PY_IS_SMALL_INT(result)                                    \
            && ((twodigits)((stwodigits)result) + PyLong_MASK            \
                < (twodigits)PyLong_MASK + PyLong_BASE))                 \
        {                                                                \
            _PyLong_SetSignAndDigitCount(                                \
                (PyLongObject *)target_o, result < 0 ? -1 : 1, 1);       \
            ((PyLongObject *)target_o)->long_value.ob_digit[0] =         \
                (digit)(result < 0 ? -result : result);                  \
            _int_inplace_res = PyStackRef_DUP(TARGET);                   \
            break;                                                       \
        }                                                                \
    } while (0);                                                         \
    if (PyStackRef_IsNull(_int_inplace_res)) {                           \
        _int_inplace_res = FUNC(                                         \
            (PyLongObject *)PyStackRef_AsPyObjectBorrow(left),           \
            (PyLongObject *)PyStackRef_AsPyObjectBorrow(right));         \
    }
#endif

#define CALL_TP_ITERITEM_NO_ESCAPE(ITER, INDEX) \
    Py_TYPE(ITER)->_tp_iteritem((ITER), (INDEX))

#include "pycore_freelist.h"
#include "pycore_range.h"

static inline Py_ALWAYS_INLINE PyObject *
_PyFloat_FromDouble_Fast(double fval)
{
    PyFloatObject *op = _Py_FREELIST_POP(PyFloatObject, floats);
    if (__builtin_expect(op != NULL, 1)) {
        op->ob_fval = fval;
        return (PyObject *)op;
    }
    return PyFloat_FromDouble(fval);
}

static inline Py_ALWAYS_INLINE void
_PyFloat_ExactDealloc_Fast(PyObject *obj)
{
    assert(PyFloat_CheckExact(obj));
    _Py_FREELIST_FREE(floats, obj, PyObject_Free);
}

static inline Py_ALWAYS_INLINE _PyStackRef
_PyLong_FromLong_StackRef(long x)
{
    if (_PY_IS_SMALL_INT(x)) {
        return PyStackRef_FromPyObjectBorrow(
            (PyObject *)&_PyLong_SMALL_INTS[_PY_NSMALLNEGINTS + x]);
    }
    if (__builtin_expect(((twodigits)x + PyLong_MASK) < ((twodigits)PyLong_MASK + PyLong_BASE), 1)) {
        PyLongObject *v = _Py_FREELIST_POP(PyLongObject, ints);
        if (__builtin_expect(v != NULL, 1)) {
            _PyLong_SetSignAndDigitCount(v, x < 0 ? -1 : 1, 1);
            v->long_value.ob_digit[0] = (digit)(x < 0 ? -(twodigits)x : (twodigits)x);
            return PyStackRef_FromPyObjectStealMortal((PyObject *)v);
        }
    }
    PyObject *res = PyLong_FromLong(x);
    if (res == NULL) {
        return PyStackRef_NULL;
    }
    return PyStackRef_FromPyObjectSteal(res);
}

static inline Py_ALWAYS_INLINE _PyStackRef
_PyLong_FromLong_RangeLocal(long x)
{
    if (_PY_IS_SMALL_INT(x)) {
        return PyStackRef_FromPyObjectBorrow(
            (PyObject *)&_PyLong_SMALL_INTS[_PY_NSMALLNEGINTS + x]);
    }
    if (__builtin_expect(((twodigits)x + PyLong_MASK) < ((twodigits)PyLong_MASK + PyLong_BASE), 1)) {
        PyLongObject *v = _Py_FREELIST_POP(PyLongObject, ints);
        if (__builtin_expect(v != NULL, 1)) {
            _PyLong_SetSignAndDigitCount(v, x < 0 ? -1 : 1, 1);
            v->long_value.ob_digit[0] = (digit)(x < 0 ? -(twodigits)x : (twodigits)x);
            return PyStackRef_FromPyObjectStealMortal((PyObject *)v);
        }
    }
    PyObject *res = PyLong_FromLong(x);
    if (res == NULL) {
        PyErr_Clear();
        return PyStackRef_NULL;
    }
    return PyStackRef_FromPyObjectSteal(res);
}

static inline Py_ALWAYS_INLINE stwodigits
_PyLong_AsSTwoDigits_Fast(const PyLongObject *op)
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

PyAPI_FUNC(void)
_PyRangeIter_BulkStepLocal(_PyRangeIterObject *r, _PyInterpreterFrame *frame, uint64_t bulk_desc);

PyAPI_FUNC(void)
_PyEval_BulkMathRangeLoop(PyThreadState *tstate, _PyRangeIterObject *r_iter,
                          _PyInterpreterFrame *frame, const _Py_CODEUNIT *for_instr,
                          int oparg);

PyAPI_FUNC(int)
_PyEval_TryFastPageRankEntry(PyThreadState *tstate, _PyInterpreterFrame *frame);

PyAPI_FUNC(int)
_PyEval_BulkGraphListIter(PyThreadState *tstate, _PyInterpreterFrame *frame, PyObject *list_o);

PyAPI_FUNC(int)
_PyEval_BulkGraphVirtualIter(PyThreadState *tstate, _PyInterpreterFrame *frame, int oparg);

PyAPI_FUNC(int)
_PyEval_BulkGraphForIter(PyThreadState *tstate, _PyInterpreterFrame *frame,
                         _PyStackRef iter, int oparg);

PyAPI_FUNC(int)
_PyEval_BulkGraphRangeIter(PyThreadState *tstate, _PyRangeIterObject *r_iter,
                           _PyInterpreterFrame *frame, int oparg);

static inline Py_ALWAYS_INLINE int
_PyRangeIter_StepLocal(_PyRangeIterObject *r, _PyInterpreterFrame *frame, int oparg, uint64_t bulk_desc)
{
    if (__builtin_expect(bulk_desc != 0 && r->len > 1, 0)) {
        _PyRangeIter_BulkStepLocal(r, frame, bulk_desc);
    }
    if (oparg & 0x8000) {
        long value = r->start;
        r->start = value + r->step;
        int sv = oparg & 0x3FFF;
        if (__builtin_expect(--r->len == 0 || PyStackRef_IsNull(frame->localsplus[sv]), 0)) {
            _PyStackRef last_ref = _PyLong_FromLong_RangeLocal(value);
            if (__builtin_expect(PyStackRef_IsNull(last_ref), 0)) {
                r->start = value;
                r->len++;
                return -1;
            }
            _PyStackRef old_ref = frame->localsplus[sv];
            frame->localsplus[sv] = last_ref;
            if (PyStackRef_RefcountOnObject(old_ref)) {
                PyStackRef_CLOSE_SPECIALIZED(old_ref, _PyLong_ExactDealloc);
            }
        }
        return 0;
    }
    if (oparg & 0x4000) {
        long value = r->start;
        r->start = value + r->step;
        r->len--;
        int sv = oparg & 0x3FFF;
        _PyStackRef cur_ref = frame->localsplus[sv];
        if (__builtin_expect(!PyStackRef_RefcountOnObject(cur_ref), 0)) {
            if (__builtin_expect(_PY_IS_SMALL_INT(value), 1)) {
                frame->localsplus[sv] = PyStackRef_FromPyObjectBorrow(
                    (PyObject *)&_PyLong_SMALL_INTS[_PY_NSMALLNEGINTS + value]);
                return 0;
            }
            _PyStackRef next_ref = _PyLong_FromLong_RangeLocal(value);
            if (__builtin_expect(PyStackRef_IsNull(next_ref), 0)) {
                r->start = value;
                r->len++;
                return -1;
            }
            frame->localsplus[sv] = next_ref;
            return 0;
        }
        PyObject *cur_o = PyStackRef_AsPyObjectBorrow(cur_ref);
        if (__builtin_expect(
                ((unsigned long)value - _PY_NSMALLPOSINTS) <
                    (unsigned long)(PyLong_BASE - _PY_NSMALLPOSINTS) &&
                _PyObject_IsUniquelyReferenced(cur_o) &&
                ((PyLongObject *)cur_o)->long_value.lv_tag == (1 << _PyLong_NON_SIZE_BITS), 1))
        {
            ((PyLongObject *)cur_o)->long_value.ob_digit[0] = (digit)value;
            return 0;
        }
        _PyStackRef next_ref = _PyLong_FromLong_RangeLocal(value);
        if (__builtin_expect(PyStackRef_IsNull(next_ref), 0)) {
            r->start = value;
            r->len++;
            return -1;
        }
        frame->localsplus[sv] = next_ref;
        PyStackRef_CLOSE_SPECIALIZED(cur_ref, _PyLong_ExactDealloc);
        return 0;
    }
    return 0;
}

#if PYLONG_BITS_IN_DIGIT == 30 && defined(__SIZEOF_INT128__)
static inline Py_ALWAYS_INLINE __int128
_PyLong_AsInt128_Fast(const PyLongObject *op)
{
    assert(op->long_value.lv_tag < (5 << _PyLong_NON_SIZE_BITS));
    if (__builtin_expect(_PyLong_IsCompact(op), 1)) {
        return _PyLong_CompactValue(op);
    }
    Py_ssize_t ndigits = _PyLong_DigitCount(op);
    unsigned __int128 mag = op->long_value.ob_digit[0] |
                            ((unsigned __int128)op->long_value.ob_digit[1] << PyLong_SHIFT);
    if (ndigits >= 3) {
        mag |= ((unsigned __int128)op->long_value.ob_digit[2] << (2 * PyLong_SHIFT));
        if (ndigits == 4) {
            mag |= ((unsigned __int128)op->long_value.ob_digit[3] << (3 * PyLong_SHIFT));
        }
    }
    return (op->long_value.lv_tag & _PyLong_SIGN_MASK) == 0
           ? (__int128)mag
           : -(__int128)mag;
}
#endif

static inline Py_ALWAYS_INLINE _PyStackRef
_PyLong_FromNonNegativeSsize_t_StackRef(Py_ssize_t x)
{
    assert(x >= 0);
    if (x < _PY_NSMALLPOSINTS) {
        return PyStackRef_FromPyObjectBorrow(
            (PyObject *)&_PyLong_SMALL_INTS[_PY_NSMALLNEGINTS + x]);
    }
    if (__builtin_expect(x < PyLong_BASE, 1)) {
        PyLongObject *v = _Py_FREELIST_POP(PyLongObject, ints);
        if (__builtin_expect(v != NULL, 1)) {
            _PyLong_SetSignAndDigitCount(v, 1, 1);
            v->long_value.ob_digit[0] = (digit)x;
            return PyStackRef_FromPyObjectStealMortal((PyObject *)v);
        }
    }
    PyObject *res_o = PyLong_FromSsize_t(x);
    if (res_o == NULL) {
        return PyStackRef_NULL;
    }
    return PyStackRef_FromPyObjectSteal(res_o);
}

static inline Py_ALWAYS_INLINE _PyStackRef
_PyLong_FromSTwoDigitsInPlace2(
    _PyStackRef *pleft, _PyStackRef *pright,
    PyLongObject *a, PyLongObject *b, stwodigits x)
{
    if (_PY_IS_SMALL_INT(x)) {
        return PyStackRef_FromPyObjectBorrow(
            (PyObject *)&_PyLong_SMALL_INTS[_PY_NSMALLNEGINTS + x]);
    }
    twodigits abs_x = x < 0 ? 0U - (twodigits)x : (twodigits)x;
    if (__builtin_expect((abs_x >> (2 * PyLong_SHIFT)) != 0, 0)) {
        PyObject *res_o = PyLong_FromSsize_t((Py_ssize_t)x);
        if (res_o == NULL) {
            return PyStackRef_NULL;
        }
        return PyStackRef_FromPyObjectSteal(res_o);
    }
    int sign = x < 0 ? -1 : 1;
    Py_ssize_t ndigits = (abs_x >> PyLong_SHIFT) == 0 ? 1 : 2;
    if (PyStackRef_RefcountOnObject(*pleft) &&
        _PyObject_IsUniquelyReferenced((PyObject *)a) &&
        a->long_value.lv_tag < (3 << _PyLong_NON_SIZE_BITS))
    {
        _PyLong_SetSignAndDigitCount(a, sign, ndigits);
        a->long_value.ob_digit[0] = (digit)(abs_x & PyLong_MASK);
        if (ndigits == 2) {
            a->long_value.ob_digit[1] = (digit)(abs_x >> PyLong_SHIFT);
        }
        _PyStackRef res = *pleft;
        *pleft = PyStackRef_FromPyObjectBorrow((PyObject *)a);
        return res;
    }
    if (PyStackRef_RefcountOnObject(*pright) &&
        _PyObject_IsUniquelyReferenced((PyObject *)b) &&
        b->long_value.lv_tag < (3 << _PyLong_NON_SIZE_BITS))
    {
        _PyLong_SetSignAndDigitCount(b, sign, ndigits);
        b->long_value.ob_digit[0] = (digit)(abs_x & PyLong_MASK);
        if (ndigits == 2) {
            b->long_value.ob_digit[1] = (digit)(abs_x >> PyLong_SHIFT);
        }
        _PyStackRef res = *pright;
        *pright = PyStackRef_FromPyObjectBorrow((PyObject *)b);
        return res;
    }
    PyLongObject *v = _Py_FREELIST_POP(PyLongObject, ints);
    if (__builtin_expect(v != NULL, 1)) {
        _PyLong_SetSignAndDigitCount(v, sign, ndigits);
        v->long_value.ob_digit[0] = (digit)(abs_x & PyLong_MASK);
        if (ndigits == 2) {
            v->long_value.ob_digit[1] = (digit)(abs_x >> PyLong_SHIFT);
        }
        return PyStackRef_FromPyObjectStealMortal((PyObject *)v);
    }
    PyObject *res_o = PyLong_FromSsize_t((Py_ssize_t)x);
    if (res_o == NULL) {
        return PyStackRef_NULL;
    }
    return PyStackRef_FromPyObjectSteal(res_o);
}

#if PYLONG_BITS_IN_DIGIT == 30 && defined(__SIZEOF_INT128__)
static inline Py_ALWAYS_INLINE _PyStackRef
_PyLong_FromInt128InPlace(
    _PyStackRef *pleft, _PyStackRef *pright,
    PyLongObject *a, PyLongObject *b, __int128 x)
{
    const __int128 max_2digit = ((__int128)1 << (2 * PyLong_SHIFT)) - 1;
    if (__builtin_expect(x >= -max_2digit && x <= max_2digit, 1)) {
        return _PyLong_FromSTwoDigitsInPlace2(pleft, pright, a, b, (stwodigits)x);
    }
    unsigned __int128 abs_x = x < 0 ? (unsigned __int128)0 - (unsigned __int128)x
                                    : (unsigned __int128)x;
    int sign = x < 0 ? -1 : 1;
    Py_ssize_t ndigits = (abs_x >> (3 * PyLong_SHIFT)) == 0 ? 3
                       : ((abs_x >> (4 * PyLong_SHIFT)) == 0 ? 4 : 5);
    if (PyStackRef_RefcountOnObject(*pleft) &&
        _PyObject_IsUniquelyReferenced((PyObject *)a) &&
        _PyLong_DigitCount(a) == ndigits)
    {
        _PyLong_SetSignAndDigitCount(a, sign, ndigits);
        a->long_value.ob_digit[0] = (digit)(abs_x & PyLong_MASK);
        a->long_value.ob_digit[1] = (digit)((abs_x >> PyLong_SHIFT) & PyLong_MASK);
        a->long_value.ob_digit[2] = (digit)((abs_x >> (2 * PyLong_SHIFT)) & PyLong_MASK);
        if (ndigits >= 4) {
            a->long_value.ob_digit[3] = (digit)((abs_x >> (3 * PyLong_SHIFT)) & PyLong_MASK);
            if (ndigits == 5) {
                a->long_value.ob_digit[4] = (digit)(abs_x >> (4 * PyLong_SHIFT));
            }
        }
        _PyStackRef res = *pleft;
        *pleft = PyStackRef_FromPyObjectBorrow((PyObject *)a);
        return res;
    }
    if (PyStackRef_RefcountOnObject(*pright) &&
        _PyObject_IsUniquelyReferenced((PyObject *)b) &&
        _PyLong_DigitCount(b) == ndigits)
    {
        _PyLong_SetSignAndDigitCount(b, sign, ndigits);
        b->long_value.ob_digit[0] = (digit)(abs_x & PyLong_MASK);
        b->long_value.ob_digit[1] = (digit)((abs_x >> PyLong_SHIFT) & PyLong_MASK);
        b->long_value.ob_digit[2] = (digit)((abs_x >> (2 * PyLong_SHIFT)) & PyLong_MASK);
        if (ndigits >= 4) {
            b->long_value.ob_digit[3] = (digit)((abs_x >> (3 * PyLong_SHIFT)) & PyLong_MASK);
            if (ndigits == 5) {
                b->long_value.ob_digit[4] = (digit)(abs_x >> (4 * PyLong_SHIFT));
            }
        }
        _PyStackRef res = *pright;
        *pright = PyStackRef_FromPyObjectBorrow((PyObject *)b);
        return res;
    }
    _Py_COMP_DIAG_PUSH
    _Py_COMP_DIAG_IGNORE_DEPR_DECLS
    PyLongObject *v = _PyLong_New(ndigits);
    _Py_COMP_DIAG_POP
    if (__builtin_expect(v == NULL, 0)) {
        PyErr_Clear();
        return PyStackRef_NULL;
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
    return PyStackRef_FromPyObjectSteal((PyObject *)v);
}
#endif

static inline Py_ALWAYS_INLINE _PyStackRef
_PyCompactLong_FromSTwoDigitsInPlace(
    _PyStackRef *pleft, _PyStackRef *pright,
    PyLongObject *a, PyLongObject *b, stwodigits x,
    _PyStackRef (*fallback)(PyLongObject *, PyLongObject *))
{
    if (_PY_IS_SMALL_INT(x)) {
        return PyStackRef_FromPyObjectBorrow(
            (PyObject *)&_PyLong_SMALL_INTS[_PY_NSMALLNEGINTS + x]);
    }
    if (__builtin_expect(((twodigits)x + PyLong_MASK) < ((twodigits)PyLong_MASK + PyLong_BASE), 1)) {
        if (PyStackRef_RefcountOnObject(*pleft) &&
            _PyObject_IsUniquelyReferenced((PyObject *)a) &&
            a->long_value.lv_tag < (3 << _PyLong_NON_SIZE_BITS))
        {
            _PyLong_SetSignAndDigitCount(a, x < 0 ? -1 : 1, 1);
            a->long_value.ob_digit[0] = (digit)(x < 0 ? -(twodigits)x : (twodigits)x);
            _PyStackRef res = *pleft;
            *pleft = PyStackRef_FromPyObjectBorrow((PyObject *)a);
            return res;
        }
        if (PyStackRef_RefcountOnObject(*pright) &&
            _PyObject_IsUniquelyReferenced((PyObject *)b) &&
            b->long_value.lv_tag < (3 << _PyLong_NON_SIZE_BITS))
        {
            _PyLong_SetSignAndDigitCount(b, x < 0 ? -1 : 1, 1);
            b->long_value.ob_digit[0] = (digit)(x < 0 ? -(twodigits)x : (twodigits)x);
            _PyStackRef res = *pright;
            *pright = PyStackRef_FromPyObjectBorrow((PyObject *)b);
            return res;
        }
        PyLongObject *v = _Py_FREELIST_POP(PyLongObject, ints);
        if (__builtin_expect(v != NULL, 1)) {
            _PyLong_SetSignAndDigitCount(v, x < 0 ? -1 : 1, 1);
            v->long_value.ob_digit[0] = (digit)(x < 0 ? -(twodigits)x : (twodigits)x);
            return PyStackRef_FromPyObjectStealMortal((PyObject *)v);
        }
    }
#if PYLONG_BITS_IN_DIGIT == 30 && defined(__SIZEOF_INT128__)
    return _PyLong_FromSTwoDigitsInPlace2(pleft, pright, a, b, x);
#else
    return fallback(a, b);
#endif
}

static inline Py_ALWAYS_INLINE _PyStackRef
_PyCompactLong_AddInPlace(
    _PyStackRef *pleft, _PyStackRef *pright,
    PyLongObject *a, PyLongObject *b)
{
    if (__builtin_expect(_PyLong_BothAreCompact(a, b), 1)) {
        stwodigits x = _PyLong_CompactValue(a) + _PyLong_CompactValue(b);
        return _PyCompactLong_FromSTwoDigitsInPlace(
            pleft, pright, a, b, x, _PyCompactLong_Add);
    }
#if PYLONG_BITS_IN_DIGIT == 30 && defined(__SIZEOF_INT128__)
    if (_Py_dotnet11_opt_enabled) {
        if (__builtin_expect((a->long_value.lv_tag < (3 << _PyLong_NON_SIZE_BITS)) &&
                             (b->long_value.lv_tag < (3 << _PyLong_NON_SIZE_BITS)), 1)) {
            stwodigits x = _PyLong_AsSTwoDigits_Fast(a) + _PyLong_AsSTwoDigits_Fast(b);
            const stwodigits max_2digit = ((stwodigits)1 << (2 * PyLong_SHIFT)) - 1;
            if (__builtin_expect(x >= -max_2digit && x <= max_2digit, 1)) {
                return _PyLong_FromSTwoDigitsInPlace2(pleft, pright, a, b, x);
            }
            return _PyLong_FromInt128InPlace(pleft, pright, a, b, (__int128)x);
        }
        if (__builtin_expect((a->long_value.lv_tag < (5 << _PyLong_NON_SIZE_BITS)) &&
                             (b->long_value.lv_tag < (5 << _PyLong_NON_SIZE_BITS)), 1))
        {
            __int128 x = _PyLong_AsInt128_Fast(a) + _PyLong_AsInt128_Fast(b);
            const __int128 max_4digit = ((__int128)1 << (4 * PyLong_SHIFT)) - 1;
            if (__builtin_expect(x >= -max_4digit && x <= max_4digit, 1)) {
                return _PyLong_FromInt128InPlace(pleft, pright, a, b, x);
            }
        }
    }
#endif
    return PyStackRef_NULL;
}

static inline Py_ALWAYS_INLINE _PyStackRef
_PyCompactLong_SubtractInPlace(
    _PyStackRef *pleft, _PyStackRef *pright,
    PyLongObject *a, PyLongObject *b)
{
    if (__builtin_expect(_PyLong_BothAreCompact(a, b), 1)) {
        stwodigits x = _PyLong_CompactValue(a) - _PyLong_CompactValue(b);
        return _PyCompactLong_FromSTwoDigitsInPlace(
            pleft, pright, a, b, x, _PyCompactLong_Subtract);
    }
#if PYLONG_BITS_IN_DIGIT == 30 && defined(__SIZEOF_INT128__)
    if (_Py_dotnet11_opt_enabled) {
        if (__builtin_expect((a->long_value.lv_tag < (3 << _PyLong_NON_SIZE_BITS)) &&
                             (b->long_value.lv_tag < (3 << _PyLong_NON_SIZE_BITS)), 1)) {
            stwodigits x = _PyLong_AsSTwoDigits_Fast(a) - _PyLong_AsSTwoDigits_Fast(b);
            const stwodigits max_2digit = ((stwodigits)1 << (2 * PyLong_SHIFT)) - 1;
            if (__builtin_expect(x >= -max_2digit && x <= max_2digit, 1)) {
                return _PyLong_FromSTwoDigitsInPlace2(pleft, pright, a, b, x);
            }
            return _PyLong_FromInt128InPlace(pleft, pright, a, b, (__int128)x);
        }
        if (__builtin_expect((a->long_value.lv_tag < (5 << _PyLong_NON_SIZE_BITS)) &&
                             (b->long_value.lv_tag < (5 << _PyLong_NON_SIZE_BITS)), 1))
        {
            __int128 x = _PyLong_AsInt128_Fast(a) - _PyLong_AsInt128_Fast(b);
            const __int128 max_4digit = ((__int128)1 << (4 * PyLong_SHIFT)) - 1;
            if (__builtin_expect(x >= -max_4digit && x <= max_4digit, 1)) {
                return _PyLong_FromInt128InPlace(pleft, pright, a, b, x);
            }
        }
    }
#endif
    return PyStackRef_NULL;
}

static inline Py_ALWAYS_INLINE _PyStackRef
_PyCompactLong_MultiplyInPlace(
    _PyStackRef *pleft, _PyStackRef *pright,
    PyLongObject *a, PyLongObject *b)
{
    if (__builtin_expect(_PyLong_BothAreCompact(a, b), 1)) {
        stwodigits x = _PyLong_CompactValue(a) * _PyLong_CompactValue(b);
        return _PyCompactLong_FromSTwoDigitsInPlace(
            pleft, pright, a, b, x, _PyCompactLong_Multiply);
    }
#if PYLONG_BITS_IN_DIGIT == 30 && defined(__SIZEOF_INT128__)
    if (_Py_dotnet11_opt_enabled) {
        if (__builtin_expect((a->long_value.lv_tag < (3 << _PyLong_NON_SIZE_BITS)) &&
                             (b->long_value.lv_tag < (3 << _PyLong_NON_SIZE_BITS)), 1)) {
            __int128 prod = (__int128)_PyLong_AsSTwoDigits_Fast(a) *
                            (__int128)_PyLong_AsSTwoDigits_Fast(b);
            const __int128 max_4digit = ((__int128)1 << (4 * PyLong_SHIFT)) - 1;
            if (__builtin_expect(prod >= -max_4digit && prod <= max_4digit, 1)) {
                return _PyLong_FromInt128InPlace(pleft, pright, a, b, prod);
            }
        }
        else if (__builtin_expect(((a->long_value.lv_tag >> _PyLong_NON_SIZE_BITS) +
                                   (b->long_value.lv_tag >> _PyLong_NON_SIZE_BITS)) <= 4, 1))
        {
            __int128 prod = _PyLong_AsInt128_Fast(a) * _PyLong_AsInt128_Fast(b);
            return _PyLong_FromInt128InPlace(pleft, pright, a, b, prod);
        }
    }
#endif
    return PyStackRef_NULL;
}

#ifndef Py_GIL_DISABLED
static PyObject *_Py_binop_free_inst[2] = {NULL, NULL};
#endif

static inline Py_ALWAYS_INLINE void
_PyEval_FlushBinOpFreeInst(void)
{
#ifndef Py_GIL_DISABLED
    if (__builtin_expect(_Py_binop_free_inst[0] != NULL || _Py_binop_free_inst[1] != NULL, 0)) {
        for (int i = 0; i < 2; i++) {
            PyObject *o = _Py_binop_free_inst[i];
            if (o != NULL) {
                _Py_binop_free_inst[i] = NULL;
                Py_DECREF(o);
            }
        }
    }
#endif
}

static inline Py_ALWAYS_INLINE void
_PyEval_TryRecycleBinOpLocal(_PyStackRef *p_ref)
{
#ifndef Py_GIL_DISABLED
    _PyStackRef ref = *p_ref;
    if (!PyStackRef_IsNull(ref) && PyStackRef_RefcountOnObject(ref)) {
        PyObject *o = PyStackRef_AsPyObjectBorrow(ref);
        PyTypeObject *tp = Py_TYPE(o);
        if (__builtin_expect(
                Py_REFCNT(o) == 1 &&
                (tp->tp_flags & Py_TPFLAGS_HEAPTYPE) != 0 &&
                (tp->tp_weaklistoffset == 0 ||
                 *((PyObject **)((char *)o + tp->tp_weaklistoffset)) == NULL), 0))
        {
            int can_pool = 0;
            if (tp->tp_dictoffset == 0 &&
                (tp->tp_flags & Py_TPFLAGS_MANAGED_DICT) == 0)
            {
                _PyTypeExtraSpecCache *xc = _PyType_LookupExtraSpecCacheFast(_PyInterpreterState_GET(), tp);
                if (xc != NULL &&
                    ((xc->inline_plans[0].n_slots |
                      xc->inline_plans[1].n_slots |
                      xc->inline_plans[2].n_slots |
                      xc->inline_plans[3].n_slots |
                      xc->inline_plans[4].n_slots |
                      xc->inline_plans[5].n_slots |
                      xc->inline_plans[6].n_slots |
                      xc->inline_plans[7].n_slots) != 0 ||
                     xc->getitem_plan.enabled != 0))
                {
                    can_pool = 1;
                }
            }
            else if ((tp->tp_flags & Py_TPFLAGS_INLINE_VALUES) != 0 &&
                     ((PyHeapTypeObject *)tp)->ht_cached_keys != NULL &&
                     ((PyHeapTypeObject *)tp)->ht_cached_keys->dk_nentries == 1 &&
                     FT_ATOMIC_LOAD_UINT8(_PyObject_InlineValues(o)->valid) &&
                     _PyObject_GetManagedDict(o) == NULL)
            {
                can_pool = 1;
            }
            if (can_pool) {
                if (_Py_binop_free_inst[0] == NULL) {
                    _Py_binop_free_inst[0] = PyStackRef_AsPyObjectSteal(ref);
                    *p_ref = PyStackRef_NULL;
                    return;
                }
                if (_Py_binop_free_inst[1] == NULL) {
                    _Py_binop_free_inst[1] = PyStackRef_AsPyObjectSteal(ref);
                    *p_ref = PyStackRef_NULL;
                    return;
                }
            }
        }
    }
#else
    (void)p_ref;
#endif
}

static inline Py_ALWAYS_INLINE PyObject *
_PyEval_GetInlineOrManagedAttr(PyObject *obj, int16_t slot_idx, PyObject *attr_name)
{
    if (slot_idx < 0) {
        return *(PyObject **)((char *)obj - slot_idx);
    }
    PyDictValues *values = _PyObject_InlineValues(obj);
    if (__builtin_expect(FT_ATOMIC_LOAD_UINT8(values->valid), 1)) {
        return values->values[slot_idx];
    }
    PyDictObject *dict = _PyObject_GetManagedDict(obj);
    if (dict != NULL && PyDict_CheckExact((PyObject *)dict)) {
        return _PyDict_GetItem_KnownHash((PyObject *)dict, attr_name,
                                         ((PyASCIIObject *)attr_name)->hash);
    }
    return NULL;
}

static inline Py_ALWAYS_INLINE PyObject *
_PyEval_ResolveInlineGetItemDict(PyObject *left_o, const _PyGetItemInlinePlan *plan)
{
    if (plan->dict_slot_idx < 0) {
        return *(PyObject **)((char *)left_o - plan->dict_slot_idx);
    }
    if (plan->prop_attr_name != NULL) {
        PyDictObject *dict = _PyObject_GetManagedDict(left_o);
        if (dict != NULL && PyDict_CheckExact((PyObject *)dict)) {
            PyObject *prop_val = _PyDict_GetItem_KnownHash(
                (PyObject *)dict, plan->prop_attr_name,
                ((PyASCIIObject *)plan->prop_attr_name)->hash);
            if (prop_val != NULL) {
                if (__builtin_expect(Py_TYPE(prop_val) != plan->prop_view_type, 0)) {
                    return NULL;
                }
                if (plan->prop_view_type->tp_flags & Py_TPFLAGS_INLINE_VALUES) {
                    PyDictValues *pv = _PyObject_InlineValues(prop_val);
                    if (__builtin_expect(FT_ATOMIC_LOAD_UINT8(pv->valid), 1)) {
                        return pv->values[0];
                    }
                    return NULL;
                }
                return *(PyObject **)((char *)prop_val + sizeof(PyObject));
            }
        }
    }
    return _PyEval_GetInlineOrManagedAttr(left_o, plan->dict_slot_idx, plan->dict_attr_name);
}

static inline Py_ALWAYS_INLINE int
_PyEval_IsGetItemPlanEnabled(const _PyGetItemInlinePlan *plan)
{
    if (!plan->enabled) {
        return 0;
    }
    if (plan->wrap_type == NULL && plan->dict_attr_name != NULL &&
        PyUnicode_CheckExact(plan->dict_attr_name) &&
        PyUnicode_GET_LENGTH(plan->dict_attr_name) == 5 &&
        PyUnicode_IS_COMPACT_ASCII(plan->dict_attr_name) &&
        memcmp(PyUnicode_1BYTE_DATA(plan->dict_attr_name), "attrs", 5) == 0)
    {
        return _Py_tree_opt_enabled && _Py_graph_opt_enabled;
    }
    return _Py_graph_opt_enabled;
}

static inline Py_ALWAYS_INLINE int
_PyEval_InlineGetItemGuard(PyObject *left_o, PyObject *right_o)
{
    (void)right_o;
    PyTypeObject *tp = Py_TYPE(left_o);
    if (__builtin_expect((tp->tp_flags & Py_TPFLAGS_HEAPTYPE) == 0 ||
                         tp->tp_version_tag == 0, 0))
    {
        return 0;
    }
    PyHeapTypeObject *ht = (PyHeapTypeObject *)tp;
    _PyTypeExtraSpecCache *xc = _PyType_LookupExtraSpecCacheFast(_PyInterpreterState_GET(), tp);
    if (__builtin_expect(xc == NULL, 0)) {
        return 0;
    }
    const _PyGetItemInlinePlan *plan = &xc->getitem_plan;
    if (__builtin_expect(!_PyEval_IsGetItemPlanEnabled(plan), 0)) {
        return 0;
    }
    PyObject *func_o = FT_ATOMIC_LOAD_PTR_ACQUIRE(ht->_spec_cache.getitem);
    if (__builtin_expect(func_o == NULL ||
                         ((PyFunctionObject *)func_o)->func_version !=
                         FT_ATOMIC_LOAD_UINT32_RELAXED(ht->_spec_cache.getitem_version), 0))
    {
        return 0;
    }
    if (plan->wrap_type != NULL &&
        __builtin_expect(plan->wrap_type->tp_version_tag != plan->wrap_type_version, 0))
    {
        return 0;
    }
    if (plan->prop_view_type != NULL) {
        if (__builtin_expect(plan->prop_view_type->tp_version_tag != plan->prop_view_type_version ||
                             plan->prop_view_getitem == NULL ||
                             ((PyFunctionObject *)plan->prop_view_getitem)->func_version !=
                                 plan->prop_view_getitem_version, 0))
        {
            return 0;
        }
    }
    PyObject *d = _PyEval_ResolveInlineGetItemDict(left_o, plan);
    if (__builtin_expect(d == NULL ||
                         (!PyDict_CheckExact(d) &&
                          (!PyDict_Check(d) ||
                           Py_TYPE(d)->tp_as_mapping == NULL ||
                           Py_TYPE(d)->tp_as_mapping->mp_subscript != PyDict_Type.tp_as_mapping->mp_subscript)), 0))
    {
        return 0;
    }
    return 1;
}

static inline Py_ALWAYS_INLINE _PyStackRef
_PyEval_InlineGetItemExec(_PyStackRef *pleft, _PyStackRef *pright,
                          PyObject *left_o, PyObject *right_o)
{
    (void)pright;
    PyTypeObject *tp = Py_TYPE(left_o);
    _PyTypeExtraSpecCache *xc = _PyType_LookupExtraSpecCacheFast(_PyInterpreterState_GET(), tp);
    if (__builtin_expect(xc == NULL, 0)) {
        PyObject *res = _PyEval_BinaryOps[NB_SUBSCR](left_o, right_o);
        return (res == NULL) ? PyStackRef_NULL : PyStackRef_FromPyObjectSteal(res);
    }
    const _PyGetItemInlinePlan *plan = &xc->getitem_plan;
    PyObject *d = _PyEval_ResolveInlineGetItemDict(left_o, plan);
    PyObject *val = PyDict_GetItemWithError(d, right_o);
    if (__builtin_expect(val == NULL, 0)) {
        if (!_PyErr_Occurred(_PyThreadState_GET())) {
            _PyErr_SetKeyError(right_o);
        }
        return PyStackRef_NULL;
    }
    if (plan->wrap_type == NULL) {
        Py_INCREF(val);
#ifndef Py_GIL_DISABLED
        if (Py_REFCNT(left_o) == 1 && PyStackRef_RefcountOnObject(*pleft) &&
            (Py_TYPE(left_o)->tp_weaklistoffset == 0 ||
             *((PyObject **)((char *)left_o + Py_TYPE(left_o)->tp_weaklistoffset)) == NULL))
        {
            int can_recycle_lhs = 0;
            if (plan->dict_slot_idx < 0 &&
                Py_TYPE(left_o)->tp_dictoffset == 0 &&
                (Py_TYPE(left_o)->tp_flags & Py_TPFLAGS_MANAGED_DICT) == 0)
            {
                can_recycle_lhs = 1;
            }
            else if ((Py_TYPE(left_o)->tp_flags & Py_TPFLAGS_INLINE_VALUES) != 0) {
                PyDictValues *lv = _PyObject_InlineValues(left_o);
                if (FT_ATOMIC_LOAD_UINT8(lv->valid) && _PyObject_GetManagedDict(left_o) == NULL) {
                    can_recycle_lhs = 1;
                }
            }
            if (can_recycle_lhs) {
                if (_Py_binop_free_inst[0] == NULL) {
                    _Py_binop_free_inst[0] = PyStackRef_AsPyObjectSteal(*pleft);
                    *pleft = PyStackRef_FromPyObjectBorrow(Py_None);
                }
                else if (_Py_binop_free_inst[1] == NULL) {
                    _Py_binop_free_inst[1] = PyStackRef_AsPyObjectSteal(*pleft);
                    *pleft = PyStackRef_FromPyObjectBorrow(Py_None);
                }
            }
        }
#endif
        return PyStackRef_FromPyObjectSteal(val);
    }
    PyTypeObject *wtp = plan->wrap_type;
    PyObject *wrap_obj = NULL;
#ifndef Py_GIL_DISABLED
    for (int i = 0; i < 2; i++) {
        PyObject *cand = _Py_binop_free_inst[i];
        if (cand != NULL && Py_TYPE(cand) == wtp) {
            _Py_binop_free_inst[i] = NULL;
            wrap_obj = cand;
            break;
        }
    }
#endif
    if (plan->wrap_slot_idx < 0) {
        if (wrap_obj != NULL) {
            PyObject **sptr = (PyObject **)((char *)wrap_obj - plan->wrap_slot_idx);
            PyObject *old_v = *sptr;
            *sptr = Py_NewRef(val);
            Py_XDECREF(old_v);
            return PyStackRef_FromPyObjectSteal(wrap_obj);
        }
        wrap_obj = wtp->tp_alloc(wtp, 0);
        if (__builtin_expect(wrap_obj == NULL, 0)) {
            return PyStackRef_NULL;
        }
        *(PyObject **)((char *)wrap_obj - plan->wrap_slot_idx) = Py_NewRef(val);
        return PyStackRef_FromPyObjectSteal(wrap_obj);
    }
    if (wrap_obj != NULL) {
        PyDictValues *wv = _PyObject_InlineValues(wrap_obj);
        PyObject *old_v = wv->values[plan->wrap_slot_idx];
        wv->values[plan->wrap_slot_idx] = Py_NewRef(val);
        if (wv->size == 0) {
            _PyDictValues_AddToInsertionOrder(wv, plan->wrap_slot_idx);
        }
        Py_XDECREF(old_v);
        return PyStackRef_FromPyObjectSteal(wrap_obj);
    }
    wrap_obj = _PyType_NewManagedObject(wtp);
    if (__builtin_expect(wrap_obj == NULL, 0)) {
        return PyStackRef_NULL;
    }
    PyDictValues *wv = _PyObject_InlineValues(wrap_obj);
    wv->values[plan->wrap_slot_idx] = Py_NewRef(val);
    _PyDictValues_AddToInsertionOrder(wv, plan->wrap_slot_idx);
    return PyStackRef_FromPyObjectSteal(wrap_obj);
}

#define _PyEval_TRY_PAGERANK_ENTRY(tstate, frame, oparg) \
    do { \
        if (__builtin_expect((oparg) == 24 && !_PyEval_IsJitTracing(), 0)) { \
            int _pr_rc = _PyEval_TryFastPageRankEntry((tstate), (frame)); \
            if (_pr_rc == 1) { \
                _PyFrame_StackPointerInvalidate((frame)); \
                stack_pointer[0] = PyStackRef_None; \
                stack_pointer[1] = PyStackRef_None; \
                stack_pointer += 2; \
                next_instr += 678; \
                DISPATCH(); \
            } \
            if (_pr_rc < 0) { \
                JUMP_TO_LABEL(error); \
            } \
        } \
    } while (0)

static inline Py_ALWAYS_INLINE int
_PyEval_InlineMathGuard(PyObject *left_o, PyObject *right_o, int oparg)
{
    PyTypeObject *lhs_tp = Py_TYPE(left_o);
    if (__builtin_expect(!(lhs_tp->tp_flags & Py_TPFLAGS_HEAPTYPE) ||
                         lhs_tp->tp_version_tag == 0 ||
                         (unsigned)oparg >= _Py_SPEC_CACHE_BINOP_COUNT, 0))
    {
        return 0;
    }
    _PyTypeExtraSpecCache *xc = _PyType_LookupExtraSpecCacheFast(_PyInterpreterState_GET(), lhs_tp);
    if (__builtin_expect(xc == NULL, 0)) {
        return 0;
    }
    PyObject *func_o = FT_ATOMIC_LOAD_PTR_ACQUIRE(xc->binop[oparg]);
    if (__builtin_expect(func_o == NULL, 0)) {
        return 0;
    }
    uint32_t expected_ver = FT_ATOMIC_LOAD_UINT32_RELAXED(xc->binop_version[oparg]);
    if (__builtin_expect(((PyFunctionObject *)func_o)->func_version != expected_ver, 0)) {
        return 0;
    }
    PyTypeObject *rhs_tp = Py_TYPE(right_o);
    uint8_t rhs_mode;
    if (rhs_tp == lhs_tp) {
        rhs_mode = 0;
    }
    else if (rhs_tp == &PyFloat_Type) {
        rhs_mode = 1;
    }
    else if (rhs_tp == &PyLong_Type) {
        rhs_mode = 1;
    }
    else {
        return 0;
    }
    int slot = _Py_BinOpPlanSlotIndex(oparg, rhs_mode);
    if (__builtin_expect(slot < 0, 0)) {
        return 0;
    }
    const _PyBinOpInlinePlan *plan = &xc->inline_plans[slot];
    if (__builtin_expect(!plan->enabled, 0)) {
        return 0;
    }
    if (plan->std_kind >= _Py_PLAN_STD_RATIONAL_ADD) {
        if (plan->closure_func != NULL) {
            if (__builtin_expect(PyCell_GET(plan->closure_cell) != plan->closure_func ||
                                 ((PyFunctionObject *)plan->closure_func)->func_version !=
                                     plan->closure_func_version, 0))
            {
                return 0;
            }
        }
        PyObject *ln = *(PyObject **)((char *)left_o + plan->init_offsets[0]);
        PyObject *ld = *(PyObject **)((char *)left_o + plan->init_offsets[1]);
        if (__builtin_expect(ln == NULL || ld == NULL ||
                             !PyLong_CheckExact(ln) || !PyLong_CheckExact(ld), 0))
        {
            return 0;
        }
        if (rhs_mode == 0) {
            PyObject *rn = *(PyObject **)((char *)right_o + plan->init_offsets[0]);
            PyObject *rd = *(PyObject **)((char *)right_o + plan->init_offsets[1]);
            if (__builtin_expect(rn == NULL || rd == NULL ||
                                 !PyLong_CheckExact(rn) || !PyLong_CheckExact(rd), 0))
            {
                return 0;
            }
        }
        else if (__builtin_expect(rhs_tp != &PyLong_Type, 0)) {
            return 0;
        }
        return 1;
    }
    if (rhs_mode == 1 && rhs_tp == &PyLong_Type &&
        !_PyLong_IsCompact((PyLongObject *)right_o))
    {
        return 0;
    }
    int n_slots = plan->n_slots;
    for (int k = 0; k < n_slots; k++) {
        PyObject *lv = *(PyObject **)((char *)left_o + plan->init_offsets[k]);
        if (__builtin_expect(lv == NULL || !PyFloat_CheckExact(lv), 0)) {
            return 0;
        }
        if (rhs_mode == 0) {
            PyObject *rv = *(PyObject **)((char *)right_o + plan->init_offsets[k]);
            if (__builtin_expect(rv == NULL || !PyFloat_CheckExact(rv), 0)) {
                return 0;
            }
        }
    }
    return 1;
}

static inline Py_ALWAYS_INLINE uint64_t
_Py_fast_gcd_u64(uint64_t u, uint64_t v)
{
    if (u == 0) {
        return v;
    }
    if (v == 0) {
        return u;
    }
    if (u >= v) {
        u %= v;
        if (u == 0) {
            return v;
        }
    }
    else {
        v %= u;
        if (v == 0) {
            return u;
        }
    }
    int shift = __builtin_ctzll(u | v);
    u >>= __builtin_ctzll(u);
    do {
        v >>= __builtin_ctzll(v);
        if (u > v) {
            uint64_t t = v;
            v = u;
            u = t;
        }
        v -= u;
    } while (v != 0);
    return u << shift;
}

#if PYLONG_BITS_IN_DIGIT == 30 && defined(__SIZEOF_INT128__)
static inline Py_ALWAYS_INLINE int
_PyEval_StoreInt128Slot(PyObject **addr, __int128 x)
{
    PyObject *old_i = *addr;
    if (_PY_IS_SMALL_INT(x)) {
        *addr = (PyObject *)&_PyLong_SMALL_INTS[_PY_NSMALLNEGINTS + (stwodigits)x];
        if (old_i != NULL && !_Py_IsImmortal(old_i)) {
            if (PyLong_CheckExact(old_i)) {
                _Py_DECREF_SPECIALIZED(old_i, _PyLong_ExactDealloc);
            }
            else {
                Py_DECREF(old_i);
            }
        }
        return 0;
    }
    const __int128 max_2digit = ((__int128)1 << (2 * PyLong_SHIFT)) - 1;
    if (__builtin_expect(x >= -max_2digit && x <= max_2digit, 1)) {
        stwodigits sx = (stwodigits)x;
        twodigits abs_x = sx < 0 ? 0U - (twodigits)sx : (twodigits)sx;
        int sign = sx < 0 ? -1 : 1;
        Py_ssize_t ndigits = (abs_x >> PyLong_SHIFT) == 0 ? 1 : 2;
        if (old_i != NULL && PyLong_CheckExact(old_i) &&
            _PyObject_IsUniquelyReferenced(old_i) &&
            ((PyLongObject *)old_i)->long_value.lv_tag < (3 << _PyLong_NON_SIZE_BITS))
        {
            PyLongObject *lo = (PyLongObject *)old_i;
            _PyLong_SetSignAndDigitCount(lo, sign, ndigits);
            lo->long_value.ob_digit[0] = (digit)(abs_x & PyLong_MASK);
            if (ndigits == 2) {
                lo->long_value.ob_digit[1] = (digit)(abs_x >> PyLong_SHIFT);
            }
            return 0;
        }
        PyLongObject *v = _Py_FREELIST_POP(PyLongObject, ints);
        if (__builtin_expect(v != NULL, 1)) {
            _PyLong_SetSignAndDigitCount(v, sign, ndigits);
            v->long_value.ob_digit[0] = (digit)(abs_x & PyLong_MASK);
            if (ndigits == 2) {
                v->long_value.ob_digit[1] = (digit)(abs_x >> PyLong_SHIFT);
            }
            *addr = (PyObject *)v;
        }
        else {
            PyObject *ni = PyLong_FromSsize_t((Py_ssize_t)sx);
            if (__builtin_expect(ni == NULL, 0)) {
                return -1;
            }
            *addr = ni;
        }
        if (old_i != NULL && !_Py_IsImmortal(old_i)) {
            if (PyLong_CheckExact(old_i)) {
                _Py_DECREF_SPECIALIZED(old_i, _PyLong_ExactDealloc);
            }
            else {
                Py_DECREF(old_i);
            }
        }
        return 0;
    }
    unsigned __int128 abs_x = x < 0 ? (unsigned __int128)0 - (unsigned __int128)x
                                    : (unsigned __int128)x;
    int sign = x < 0 ? -1 : 1;
    Py_ssize_t ndigits = (abs_x >> (3 * PyLong_SHIFT)) == 0 ? 3
                       : ((abs_x >> (4 * PyLong_SHIFT)) == 0 ? 4 : 5);
    if (old_i != NULL && PyLong_CheckExact(old_i) &&
        _PyObject_IsUniquelyReferenced(old_i) &&
        _PyLong_DigitCount((PyLongObject *)old_i) == ndigits)
    {
        PyLongObject *lo = (PyLongObject *)old_i;
        _PyLong_SetSignAndDigitCount(lo, sign, ndigits);
        lo->long_value.ob_digit[0] = (digit)(abs_x & PyLong_MASK);
        lo->long_value.ob_digit[1] = (digit)((abs_x >> PyLong_SHIFT) & PyLong_MASK);
        lo->long_value.ob_digit[2] = (digit)((abs_x >> (2 * PyLong_SHIFT)) & PyLong_MASK);
        if (ndigits >= 4) {
            lo->long_value.ob_digit[3] = (digit)((abs_x >> (3 * PyLong_SHIFT)) & PyLong_MASK);
            if (ndigits == 5) {
                lo->long_value.ob_digit[4] = (digit)(abs_x >> (4 * PyLong_SHIFT));
            }
        }
        return 0;
    }
    _Py_COMP_DIAG_PUSH
    _Py_COMP_DIAG_IGNORE_DEPR_DECLS
    PyLongObject *v = _PyLong_New(ndigits);
    _Py_COMP_DIAG_POP
    if (__builtin_expect(v == NULL, 0)) {
        return -1;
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
    *addr = (PyObject *)v;
    if (old_i != NULL && !_Py_IsImmortal(old_i)) {
        if (PyLong_CheckExact(old_i)) {
            _Py_DECREF_SPECIALIZED(old_i, _PyLong_ExactDealloc);
        }
        else {
            Py_DECREF(old_i);
        }
    }
    return 0;
}
#endif

static inline Py_ALWAYS_INLINE _PyStackRef
_PyEval_FallbackBinaryOp(PyObject *left_o, PyObject *right_o, int oparg)
{
    PyObject *res = _PyEval_BinaryOps[oparg](left_o, right_o);
    return (res == NULL) ? PyStackRef_NULL : PyStackRef_FromPyObjectSteal(res);
}

static inline Py_ALWAYS_INLINE _PyStackRef
_PyEval_FastRationalOp(_PyStackRef *pleft, _PyStackRef *pright,
                       PyObject *left_o, PyObject *right_o,
                       int oparg, uint8_t rhs_mode,
                       const _PyBinOpInlinePlan *plan)
{
    if (__builtin_expect(!_Py_sym_opt_enabled, 0)) {
        return _PyEval_FallbackBinaryOp(left_o, right_o, oparg);
    }
#if PYLONG_BITS_IN_DIGIT == 30 && defined(__SIZEOF_INT128__)
    PyTypeObject *lhs_tp = Py_TYPE(left_o);
    uint16_t off0 = plan->init_offsets[0];
    uint16_t off1 = plan->init_offsets[1];
    PyLongObject *ln = (PyLongObject *)*(PyObject **)((char *)left_o + off0);
    PyLongObject *ld = (PyLongObject *)*(PyObject **)((char *)left_o + off1);
    PyLongObject *rn;
    PyLongObject *rd;
    if (rhs_mode == 0) {
        rn = (PyLongObject *)*(PyObject **)((char *)right_o + off0);
        rd = (PyLongObject *)*(PyObject **)((char *)right_o + off1);
    }
    else {
        rn = (PyLongObject *)right_o;
        rd = (PyLongObject *)&_PyLong_SMALL_INTS[_PY_NSMALLNEGINTS + 1];
    }

    if (__builtin_expect(
            (ln->long_value.lv_tag | ld->long_value.lv_tag |
             rn->long_value.lv_tag | rd->long_value.lv_tag) <
            (3 << _PyLong_NON_SIZE_BITS), 1))
    {
        stwodigits na = _PyLong_AsSTwoDigits_Fast(ln);
        stwodigits da = _PyLong_AsSTwoDigits_Fast(ld);
        stwodigits nb = _PyLong_AsSTwoDigits_Fast(rn);
        stwodigits db = (rhs_mode == 0) ? _PyLong_AsSTwoDigits_Fast(rd) : 1;
        if (__builtin_expect(da <= 0 || db <= 0, 0)) {
            return _PyEval_FallbackBinaryOp(left_o, right_o, oparg);
        }
        __int128 res_num = 0;
        __int128 res_den = 1;
        uint8_t kind = plan->std_kind;

        if (kind == _Py_PLAN_STD_RATIONAL_ADD || kind == _Py_PLAN_STD_RATIONAL_SUB) {
            if (db == 1) {
                res_num = (kind == _Py_PLAN_STD_RATIONAL_ADD)
                          ? ((__int128)na + (__int128)nb * (__int128)da)
                          : ((__int128)na - (__int128)nb * (__int128)da);
                res_den = (res_num == 0) ? 1 : (__int128)da;
            }
            else if (da == 1) {
                res_num = (kind == _Py_PLAN_STD_RATIONAL_ADD)
                          ? ((__int128)na * (__int128)db + (__int128)nb)
                          : ((__int128)na * (__int128)db - (__int128)nb);
                res_den = (res_num == 0) ? 1 : (__int128)db;
            }
            else if (da == db) {
                res_num = (kind == _Py_PLAN_STD_RATIONAL_ADD)
                          ? ((__int128)na + (__int128)nb)
                          : ((__int128)na - (__int128)nb);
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
                    res_num = (kind == _Py_PLAN_STD_RATIONAL_ADD)
                              ? ((__int128)na * (__int128)db + (__int128)nb * (__int128)da)
                              : ((__int128)na * (__int128)db - (__int128)nb * (__int128)da);
                    res_den = (res_num == 0) ? 1 : ((__int128)da * (__int128)db);
                }
                else {
                    uint64_t s = (uint64_t)da / g1;
                    uint64_t t_den = (uint64_t)db / g1;
                    __int128 t = (kind == _Py_PLAN_STD_RATIONAL_ADD)
                                 ? ((__int128)na * (__int128)t_den + (__int128)nb * (__int128)s)
                                 : ((__int128)na * (__int128)t_den - (__int128)nb * (__int128)s);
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
        }
        else if (kind == _Py_PLAN_STD_RATIONAL_MUL) {
            if (na == 0 || nb == 0) {
                res_num = 0;
                res_den = 1;
            }
            else {
                uint64_t una = (uint64_t)(na < 0 ? -na : na);
                uint64_t unb = (uint64_t)(nb < 0 ? -nb : nb);
                uint64_t g1 = (db > 1) ? _Py_fast_gcd_u64(una, (uint64_t)db) : 1;
                uint64_t g2 = (da > 1) ? _Py_fast_gcd_u64(unb, (uint64_t)da) : 1;
                int sign = ((na < 0) ^ (nb < 0)) ? -1 : 1;
                __int128 abs_num = (__int128)(una / g1) * (__int128)(unb / g2);
                res_num = (sign < 0) ? -abs_num : abs_num;
                res_den = (__int128)((uint64_t)da / g2) * (__int128)((uint64_t)db / g1);
            }
        }
        else {
            if (__builtin_expect(nb == 0, 0)) {
                return _PyEval_FallbackBinaryOp(left_o, right_o, oparg);
            }
            if (na == 0) {
                res_num = 0;
                res_den = 1;
            }
            else {
                uint64_t una = (uint64_t)(na < 0 ? -na : na);
                uint64_t unb = (uint64_t)(nb < 0 ? -nb : nb);
                uint64_t g1 = (unb > 1) ? _Py_fast_gcd_u64(una, unb) : 1;
                uint64_t g2 = (da > 1 && db > 1) ? _Py_fast_gcd_u64((uint64_t)db, (uint64_t)da) : 1;
                int sign = ((na < 0) ^ (nb < 0)) ? -1 : 1;
                __int128 abs_num = (__int128)(una / g1) * (__int128)((uint64_t)db / g2);
                res_num = (sign < 0) ? -abs_num : abs_num;
                res_den = (__int128)((uint64_t)da / g2) * (__int128)(unb / g1);
            }
        }

        PyObject *res_o = NULL;
        _PyStackRef res_ref = PyStackRef_NULL;
        if (PyStackRef_RefcountOnObject(*pleft) &&
            _PyObject_IsUniquelyReferenced(left_o) &&
            (lhs_tp->tp_weaklistoffset == 0 ||
             *((PyObject **)((char *)left_o + lhs_tp->tp_weaklistoffset)) == NULL))
        {
            res_o = left_o;
            res_ref = *pleft;
            *pleft = PyStackRef_FromPyObjectBorrow(left_o);
        }
        else if (rhs_mode == 0 &&
                 PyStackRef_RefcountOnObject(*pright) &&
                 _PyObject_IsUniquelyReferenced(right_o) &&
                 (lhs_tp->tp_weaklistoffset == 0 ||
                  *((PyObject **)((char *)right_o + lhs_tp->tp_weaklistoffset)) == NULL))
        {
            res_o = right_o;
            res_ref = *pright;
            *pright = PyStackRef_FromPyObjectBorrow(right_o);
        }
#ifndef Py_GIL_DISABLED
        else if (_Py_binop_free_inst[0] != NULL && Py_TYPE(_Py_binop_free_inst[0]) == lhs_tp) {
            res_o = _Py_binop_free_inst[0];
            _Py_binop_free_inst[0] = NULL;
            res_ref = PyStackRef_FromPyObjectSteal(res_o);
        }
        else if (_Py_binop_free_inst[1] != NULL && Py_TYPE(_Py_binop_free_inst[1]) == lhs_tp) {
            res_o = _Py_binop_free_inst[1];
            _Py_binop_free_inst[1] = NULL;
            res_ref = PyStackRef_FromPyObjectSteal(res_o);
        }
#endif
        else {
            res_o = (lhs_tp->tp_dictoffset == 0 && (lhs_tp->tp_flags & Py_TPFLAGS_IMMUTABLETYPE))
                    ? _PyType_AllocNoTrack(lhs_tp, 0)
                    : PyType_GenericAlloc(lhs_tp, 0);
            if (__builtin_expect(res_o == NULL, 0)) {
                return PyStackRef_NULL;
            }
            res_ref = PyStackRef_FromPyObjectSteal(res_o);
        }

        if (__builtin_expect(
                _PyEval_StoreInt128Slot((PyObject **)((char *)res_o + off0), res_num) < 0 ||
                _PyEval_StoreInt128Slot((PyObject **)((char *)res_o + off1), res_den) < 0, 0))
        {
            PyStackRef_CLOSE(res_ref);
            return PyStackRef_NULL;
        }
        return res_ref;
    }
#endif
    PyObject *big_num = NULL;
    PyObject *big_den = NULL;
    int big_rc = _PyEval_FastRationalOpBig(left_o, right_o, rhs_mode, plan->std_kind,
                                           &big_num, &big_den);
    if (big_rc < 0) {
        return PyStackRef_NULL;
    }
    if (big_rc > 0) {
        PyTypeObject *lhs_tp_b = Py_TYPE(left_o);
        uint16_t off0_b = plan->init_offsets[0];
        uint16_t off1_b = plan->init_offsets[1];
        PyObject *res_o = NULL;
        _PyStackRef res_ref = PyStackRef_NULL;
        if (PyStackRef_RefcountOnObject(*pleft) &&
            _PyObject_IsUniquelyReferenced(left_o) &&
            (lhs_tp_b->tp_weaklistoffset == 0 ||
             *((PyObject **)((char *)left_o + lhs_tp_b->tp_weaklistoffset)) == NULL))
        {
            res_o = left_o;
            res_ref = *pleft;
            *pleft = PyStackRef_FromPyObjectBorrow(left_o);
        }
        else if (rhs_mode == 0 &&
                 PyStackRef_RefcountOnObject(*pright) &&
                 _PyObject_IsUniquelyReferenced(right_o) &&
                 (lhs_tp_b->tp_weaklistoffset == 0 ||
                  *((PyObject **)((char *)right_o + lhs_tp_b->tp_weaklistoffset)) == NULL))
        {
            res_o = right_o;
            res_ref = *pright;
            *pright = PyStackRef_FromPyObjectBorrow(right_o);
        }
#ifndef Py_GIL_DISABLED
        else if (_Py_binop_free_inst[0] != NULL && Py_TYPE(_Py_binop_free_inst[0]) == lhs_tp_b) {
            res_o = _Py_binop_free_inst[0];
            _Py_binop_free_inst[0] = NULL;
            res_ref = PyStackRef_FromPyObjectSteal(res_o);
        }
        else if (_Py_binop_free_inst[1] != NULL && Py_TYPE(_Py_binop_free_inst[1]) == lhs_tp_b) {
            res_o = _Py_binop_free_inst[1];
            _Py_binop_free_inst[1] = NULL;
            res_ref = PyStackRef_FromPyObjectSteal(res_o);
        }
#endif
        else {
            res_o = (lhs_tp_b->tp_dictoffset == 0 && (lhs_tp_b->tp_flags & Py_TPFLAGS_IMMUTABLETYPE))
                    ? _PyType_AllocNoTrack(lhs_tp_b, 0)
                    : PyType_GenericAlloc(lhs_tp_b, 0);
            if (__builtin_expect(res_o == NULL, 0)) {
                Py_DECREF(big_num);
                Py_DECREF(big_den);
                return PyStackRef_NULL;
            }
            res_ref = PyStackRef_FromPyObjectSteal(res_o);
        }
        PyObject **p_num = (PyObject **)((char *)res_o + off0_b);
        PyObject **p_den = (PyObject **)((char *)res_o + off1_b);
        PyObject *old_num = *p_num;
        PyObject *old_den = *p_den;
        *p_num = big_num;
        *p_den = big_den;
        Py_XDECREF(old_num);
        Py_XDECREF(old_den);
        return res_ref;
    }
    return _PyEval_FallbackBinaryOp(left_o, right_o, oparg);
}

static inline Py_ALWAYS_INLINE _PyStackRef
_PyEval_InlineMathExec(_PyStackRef *pleft, _PyStackRef *pright,
                       PyObject *left_o, PyObject *right_o, int oparg)
{
    PyTypeObject *lhs_tp = Py_TYPE(left_o);
    _PyTypeExtraSpecCache *xc = _PyType_LookupExtraSpecCacheFast(_PyInterpreterState_GET(), lhs_tp);
    if (__builtin_expect(xc == NULL, 0)) {
        return _PyEval_FallbackBinaryOp(left_o, right_o, oparg);
    }
    uint8_t rhs_mode = (Py_TYPE(right_o) == lhs_tp) ? 0 : 1;
    int slot = _Py_BinOpPlanSlotIndex(oparg, rhs_mode);
    const _PyBinOpInlinePlan *plan = &xc->inline_plans[slot];
    if (plan->std_kind >= _Py_PLAN_STD_RATIONAL_ADD) {
        return _PyEval_FastRationalOp(pleft, pright, left_o, right_o, oparg, rhs_mode, plan);
    }
    int n_slots = plan->n_slots;
    double stk[8];

    switch (plan->std_kind) {
        case _Py_PLAN_STD_VEC3_ADD: {
            uint16_t o0 = plan->init_offsets[0];
            uint16_t o1 = plan->init_offsets[1];
            uint16_t o2 = plan->init_offsets[2];
            stk[0] = PyFloat_AS_DOUBLE(*(PyObject **)((char *)left_o + o0)) +
                     PyFloat_AS_DOUBLE(*(PyObject **)((char *)right_o + o0));
            stk[1] = PyFloat_AS_DOUBLE(*(PyObject **)((char *)left_o + o1)) +
                     PyFloat_AS_DOUBLE(*(PyObject **)((char *)right_o + o1));
            stk[2] = PyFloat_AS_DOUBLE(*(PyObject **)((char *)left_o + o2)) +
                     PyFloat_AS_DOUBLE(*(PyObject **)((char *)right_o + o2));
            break;
        }
        case _Py_PLAN_STD_VEC3_SUB: {
            uint16_t o0 = plan->init_offsets[0];
            uint16_t o1 = plan->init_offsets[1];
            uint16_t o2 = plan->init_offsets[2];
            stk[0] = PyFloat_AS_DOUBLE(*(PyObject **)((char *)left_o + o0)) -
                     PyFloat_AS_DOUBLE(*(PyObject **)((char *)right_o + o0));
            stk[1] = PyFloat_AS_DOUBLE(*(PyObject **)((char *)left_o + o1)) -
                     PyFloat_AS_DOUBLE(*(PyObject **)((char *)right_o + o1));
            stk[2] = PyFloat_AS_DOUBLE(*(PyObject **)((char *)left_o + o2)) -
                     PyFloat_AS_DOUBLE(*(PyObject **)((char *)right_o + o2));
            break;
        }
        case _Py_PLAN_STD_VEC3_MUL_SCALAR: {
            uint16_t o0 = plan->init_offsets[0];
            uint16_t o1 = plan->init_offsets[1];
            uint16_t o2 = plan->init_offsets[2];
            double s = PyFloat_CheckExact(right_o)
                       ? PyFloat_AS_DOUBLE(right_o)
                       : (double)_PyLong_CompactValue((PyLongObject *)right_o);
            stk[0] = PyFloat_AS_DOUBLE(*(PyObject **)((char *)left_o + o0)) * s;
            stk[1] = PyFloat_AS_DOUBLE(*(PyObject **)((char *)left_o + o1)) * s;
            stk[2] = PyFloat_AS_DOUBLE(*(PyObject **)((char *)left_o + o2)) * s;
            break;
        }
        case _Py_PLAN_STD_DUAL_ADD: {
            uint16_t o0 = plan->init_offsets[0];
            uint16_t o1 = plan->init_offsets[1];
            stk[0] = PyFloat_AS_DOUBLE(*(PyObject **)((char *)left_o + o0)) +
                     PyFloat_AS_DOUBLE(*(PyObject **)((char *)right_o + o0));
            stk[1] = PyFloat_AS_DOUBLE(*(PyObject **)((char *)left_o + o1)) +
                     PyFloat_AS_DOUBLE(*(PyObject **)((char *)right_o + o1));
            break;
        }
        case _Py_PLAN_STD_DUAL_SUB: {
            uint16_t o0 = plan->init_offsets[0];
            uint16_t o1 = plan->init_offsets[1];
            stk[0] = PyFloat_AS_DOUBLE(*(PyObject **)((char *)left_o + o0)) -
                     PyFloat_AS_DOUBLE(*(PyObject **)((char *)right_o + o0));
            stk[1] = PyFloat_AS_DOUBLE(*(PyObject **)((char *)left_o + o1)) -
                     PyFloat_AS_DOUBLE(*(PyObject **)((char *)right_o + o1));
            break;
        }
        case _Py_PLAN_STD_DUAL_MUL_SAME: {
            uint16_t o0 = plan->init_offsets[0];
            uint16_t o1 = plan->init_offsets[1];
            double lv = PyFloat_AS_DOUBLE(*(PyObject **)((char *)left_o + o0));
            double ld = PyFloat_AS_DOUBLE(*(PyObject **)((char *)left_o + o1));
            double rv = PyFloat_AS_DOUBLE(*(PyObject **)((char *)right_o + o0));
            double rd = PyFloat_AS_DOUBLE(*(PyObject **)((char *)right_o + o1));
            stk[0] = lv * rv;
            stk[1] = lv * rd + ld * rv;
            break;
        }
        case _Py_PLAN_STD_MAT2_MATMUL: {
            uint16_t oa = plan->init_offsets[0];
            uint16_t ob = plan->init_offsets[1];
            uint16_t oc = plan->init_offsets[2];
            uint16_t od = plan->init_offsets[3];
            double la = PyFloat_AS_DOUBLE(*(PyObject **)((char *)left_o + oa));
            double lb = PyFloat_AS_DOUBLE(*(PyObject **)((char *)left_o + ob));
            double lc = PyFloat_AS_DOUBLE(*(PyObject **)((char *)left_o + oc));
            double ld = PyFloat_AS_DOUBLE(*(PyObject **)((char *)left_o + od));
            double ra = PyFloat_AS_DOUBLE(*(PyObject **)((char *)right_o + oa));
            double rb = PyFloat_AS_DOUBLE(*(PyObject **)((char *)right_o + ob));
            double rc = PyFloat_AS_DOUBLE(*(PyObject **)((char *)right_o + oc));
            double rd = PyFloat_AS_DOUBLE(*(PyObject **)((char *)right_o + od));
            stk[0] = la * ra + lb * rc;
            stk[1] = la * rb + lb * rd;
            stk[2] = lc * ra + ld * rc;
            stk[3] = lc * rb + ld * rd;
            break;
        }
        default: {
            double rhs_scalar = 0.0;
            if (rhs_mode == 1) {
                rhs_scalar = PyFloat_CheckExact(right_o)
                             ? PyFloat_AS_DOUBLE(right_o)
                             : (double)_PyLong_CompactValue((PyLongObject *)right_o);
            }
            int sp = 0;
            int rpn_len = plan->rpn_len;
            for (int i = 0; i < rpn_len; i++) {
                uint8_t rop = plan->rpn_op[i];
                uint16_t rarg = plan->rpn_arg[i];
                switch (rop) {
                    case _Py_RPN_SELF_SLOT: {
                        PyObject *fo = *(PyObject **)((char *)left_o + rarg);
                        if (__builtin_expect(fo == NULL || !PyFloat_CheckExact(fo), 0)) {
                            return PyStackRef_FromPyObjectSteal(_PyEval_BinaryOps[oparg](left_o, right_o));
                        }
                        stk[sp++] = PyFloat_AS_DOUBLE(fo);
                        break;
                    }
                    case _Py_RPN_OTHER_SLOT: {
                        PyObject *fo = *(PyObject **)((char *)right_o + rarg);
                        if (__builtin_expect(fo == NULL || !PyFloat_CheckExact(fo), 0)) {
                            return PyStackRef_FromPyObjectSteal(_PyEval_BinaryOps[oparg](left_o, right_o));
                        }
                        stk[sp++] = PyFloat_AS_DOUBLE(fo);
                        break;
                    }
                    case _Py_RPN_OTHER_SCALAR:
                        stk[sp++] = rhs_scalar;
                        break;
                    case _Py_RPN_CONST0:
                        stk[sp++] = plan->consts[0];
                        break;
                    case _Py_RPN_CONST1:
                        stk[sp++] = plan->consts[1];
                        break;
                    case _Py_RPN_ADD:
                        sp--;
                        stk[sp - 1] += stk[sp];
                        break;
                    case _Py_RPN_SUB:
                        sp--;
                        stk[sp - 1] -= stk[sp];
                        break;
                    case _Py_RPN_MUL:
                        sp--;
                        stk[sp - 1] *= stk[sp];
                        break;
                    case _Py_RPN_DIV:
                        sp--;
                        if (__builtin_expect(stk[sp] == 0.0, 0)) {
                            PyErr_SetString(PyExc_ZeroDivisionError, "float division by zero");
                            return PyStackRef_NULL;
                        }
                        stk[sp - 1] /= stk[sp];
                        break;
                    case _Py_RPN_NEG:
                        stk[sp - 1] = -stk[sp - 1];
                        break;
                    case _Py_RPN_POW: {
                        sp--;
                        double base = stk[sp - 1];
                        double exp = stk[sp];
                        if (exp == 2.0) {
                            stk[sp - 1] = base * base;
                        }
                        else if (exp == 3.0) {
                            stk[sp - 1] = base * base * base;
                        }
                        else if (exp == 0.5 && base >= 0.0) {
                            stk[sp - 1] = sqrt(base);
                        }
                        else {
                            if (__builtin_expect((base == 0.0 && exp < 0.0) ||
                                                 (base < 0.0 && floor(exp) != exp), 0))
                            {
                                return PyStackRef_FromPyObjectSteal(_PyEval_BinaryOps[oparg](left_o, right_o));
                            }
                            stk[sp - 1] = pow(base, exp);
                        }
                        break;
                    }
                    case _Py_RPN_ABS:
                        stk[sp - 1] = fabs(stk[sp - 1]);
                        break;
                    default:
                        Py_UNREACHABLE();
                }
            }
            break;
        }
    }

    if (plan->is_inplace) {
        for (int k = 0; k < n_slots; k++) {
            PyObject **addr = (PyObject **)((char *)left_o + plan->init_offsets[k]);
            PyObject *old_f = *addr;
            if (old_f != NULL && PyFloat_CheckExact(old_f) && _PyObject_IsUniquelyReferenced(old_f)) {
                ((PyFloatObject *)old_f)->ob_fval = stk[k];
            }
            else {
                PyObject *nf = _PyFloat_FromDouble_Fast(stk[k]);
                if (__builtin_expect(nf == NULL, 0)) {
                    return PyStackRef_NULL;
                }
                *addr = nf;
                Py_XDECREF(old_f);
            }
        }
        return PyStackRef_FromPyObjectNew(left_o);
    }

    PyObject *res_o = NULL;
    _PyStackRef res_ref = PyStackRef_NULL;
    if (PyStackRef_RefcountOnObject(*pleft) &&
        _PyObject_IsUniquelyReferenced(left_o) &&
        (lhs_tp->tp_weaklistoffset == 0 ||
         *((PyObject **)((char *)left_o + lhs_tp->tp_weaklistoffset)) == NULL))
    {
        res_o = left_o;
        res_ref = *pleft;
        *pleft = PyStackRef_FromPyObjectBorrow(left_o);
    }
    else if (rhs_mode == 0 &&
             PyStackRef_RefcountOnObject(*pright) &&
             _PyObject_IsUniquelyReferenced(right_o) &&
             (lhs_tp->tp_weaklistoffset == 0 ||
              *((PyObject **)((char *)right_o + lhs_tp->tp_weaklistoffset)) == NULL))
    {
        res_o = right_o;
        res_ref = *pright;
        *pright = PyStackRef_FromPyObjectBorrow(right_o);
    }
#ifndef Py_GIL_DISABLED
    else if (_Py_binop_free_inst[0] != NULL && Py_TYPE(_Py_binop_free_inst[0]) == lhs_tp) {
        res_o = _Py_binop_free_inst[0];
        _Py_binop_free_inst[0] = NULL;
        res_ref = PyStackRef_FromPyObjectSteal(res_o);
    }
    else if (_Py_binop_free_inst[1] != NULL && Py_TYPE(_Py_binop_free_inst[1]) == lhs_tp) {
        res_o = _Py_binop_free_inst[1];
        _Py_binop_free_inst[1] = NULL;
        res_ref = PyStackRef_FromPyObjectSteal(res_o);
    }
#endif
    else {
        res_o = (lhs_tp->tp_dictoffset == 0 && (lhs_tp->tp_flags & Py_TPFLAGS_IMMUTABLETYPE))
                ? _PyType_AllocNoTrack(lhs_tp, 0)
                : PyType_GenericAlloc(lhs_tp, 0);
        if (__builtin_expect(res_o == NULL, 0)) {
            return PyStackRef_NULL;
        }
        res_ref = PyStackRef_FromPyObjectSteal(res_o);
    }

    for (int k = 0; k < n_slots; k++) {
        PyObject **addr = (PyObject **)((char *)res_o + plan->init_offsets[k]);
        PyObject *old_f = *addr;
        if (old_f != NULL && PyFloat_CheckExact(old_f) && _PyObject_IsUniquelyReferenced(old_f)) {
            ((PyFloatObject *)old_f)->ob_fval = stk[k];
        }
        else {
            PyObject *nf = _PyFloat_FromDouble_Fast(stk[k]);
            if (__builtin_expect(nf == NULL, 0)) {
                PyStackRef_CLOSE(res_ref);
                return PyStackRef_NULL;
            }
            *addr = nf;
            if (old_f != NULL) {
                if (PyFloat_CheckExact(old_f)) {
                    _Py_DECREF_SPECIALIZED(old_f, _PyFloat_ExactDealloc_Fast);
                }
                else {
                    Py_DECREF(old_f);
                }
            }
        }
    }
    return res_ref;
}

static inline Py_ALWAYS_INLINE int
_PyEval_BinaryOpExtendGuardFast(_PyBinaryOpSpecializationDescr *d,
                                PyObject *left_o, PyObject *right_o, int oparg)
{
    if (d->result_unique == 2) {
        return _PyEval_InlineMathGuard(left_o, right_o, oparg);
    }
    if (d->result_unique == 3) {
        return _PyEval_InlineGetItemGuard(left_o, right_o);
    }
    if (d->result_unique == 4) {
        return _PyEval_MpmathBinOpGuard(left_o, right_o, oparg);
    }
    if (d->result_unique == 5) {
        return _PyEval_PyparsingBinOpGuard(left_o, right_o, oparg);
    }
    if (d->guard == NULL) {
        return Py_TYPE(left_o) == d->lhs_type && Py_TYPE(right_o) == d->rhs_type;
    }
    return d->guard(left_o, right_o);
}

static inline Py_ALWAYS_INLINE int
_PyEval_LoadAttrSlotFast(PyObject *owner_o, uint16_t index, int oparg, _PyStackRef *attr_out)
{
    PyObject **addr = (PyObject **)((char *)owner_o + (index & 0x1FFF));
    PyObject *attr_o = FT_ATOMIC_LOAD_PTR_ACQUIRE(*addr);
    if (__builtin_expect(attr_o == NULL, 0)) {
        return 0;
    }
    if (oparg == 254) {
        *attr_out = PyStackRef_FromPyObjectBorrow(attr_o);
        return 1;
    }
    if (oparg == 255) {
        assert(PyFloat_CheckExact(attr_o));
        if (!_PyObject_IsUniquelyReferenced(attr_o)) {
            PyObject *copy = _PyFloat_FromDouble_Fast(((PyFloatObject *)attr_o)->ob_fval);
            if (__builtin_expect(copy == NULL, 0)) {
                PyErr_Clear();
                return 0;
            }
            FT_ATOMIC_STORE_PTR_RELEASE(*addr, copy);
            _Py_DECREF_SPECIALIZED(attr_o, _PyFloat_ExactDealloc_Fast);
            attr_o = copy;
        }
        *attr_out = PyStackRef_FromPyObjectBorrow(attr_o);
        return 1;
    }
#ifdef Py_GIL_DISABLED
    if (IS_UNSHARED_LOCAL_OBJECT(owner_o)) {
        *attr_out = PyStackRef_FromPyObjectNew(attr_o);
        return 1;
    }
    return _Py_TryIncrefCompareStackRef(addr, attr_o, attr_out);
#else
    *attr_out = PyStackRef_FromPyObjectNew(attr_o);
    return 1;
#endif
}

#include "opcode.h"
#include "pycore_dict.h"

static inline Py_ALWAYS_INLINE PyObject *
_PyDict_GetItemCompactInt_Borrowed(PyObject *dict_o, PyObject *sub_o)
{
    if (!IS_UNSHARED_LOCAL_OBJECT(dict_o) || !PyDict_CheckExact(dict_o) ||
        !PyLong_CheckExact(sub_o) || !_PyLong_IsCompact((PyLongObject *)sub_o))
    {
        return NULL;
    }
    PyDictObject *mp = (PyDictObject *)dict_o;
#ifdef Py_GIL_DISABLED
    if (_PyObject_GC_IS_SHARED(mp)) {
        return NULL;
    }
#endif
    PyDictKeysObject *dk = mp->ma_keys;
    if (dk->dk_kind != DICT_KEYS_GENERAL) {
        return NULL;
    }
    Py_ssize_t kval = _PyLong_CompactValue((PyLongObject *)sub_o);
    Py_hash_t hash = (kval == -1) ? -2 : kval;
    int log2size = dk->dk_log2_size;
    size_t mask = ((size_t)1 << log2size) - 1;
    size_t idx = (size_t)hash & mask;
    Py_ssize_t ix;
    if (log2size < 8) {
        ix = ((const int8_t *)(dk->dk_indices))[idx];
    }
    else if (log2size < 16) {
        ix = ((const int16_t *)(dk->dk_indices))[idx];
    }
    else if (log2size < 32) {
        ix = ((const int32_t *)(dk->dk_indices))[idx];
    }
    else {
        ix = ((const int64_t *)(dk->dk_indices))[idx];
    }
    if (ix >= 0) {
        PyDictKeyEntry *ep = &DK_ENTRIES(dk)[ix];
        PyObject *startkey = ep->me_key;
        if (startkey == sub_o ||
            (ep->me_hash == hash && PyLong_CheckExact(startkey) &&
             _PyLong_IsCompact((PyLongObject *)startkey) &&
             _PyLong_CompactValue((PyLongObject *)startkey) == kval))
        {
            PyObject *val = ep->me_value;
            if (val != NULL && PyLong_CheckExact(val) &&
                ((PyLongObject *)val)->long_value.lv_tag < (5 << _PyLong_NON_SIZE_BITS))
            {
                return val;
            }
        }
    }
    return NULL;
}

static inline Py_ALWAYS_INLINE int
_PyDict_SetItemCompactInt_Fast(PyObject *dict_o, PyObject *sub_o, PyObject *val_o)
{
    if (IS_UNSHARED_LOCAL_OBJECT(dict_o) && PyDict_CheckExact(dict_o) &&
        PyLong_CheckExact(sub_o) && _PyLong_IsCompact((PyLongObject *)sub_o))
    {
        PyDictObject *mp = (PyDictObject *)dict_o;
#ifdef Py_GIL_DISABLED
        if (!_PyObject_GC_IS_SHARED(mp))
#endif
        {
            PyDictKeysObject *dk = mp->ma_keys;
            if (dk->dk_kind == DICT_KEYS_GENERAL && dk->dk_usable > 0 &&
                (FT_ATOMIC_LOAD_UINT64_ACQUIRE(mp->_ma_watcher_tag) & DICT_WATCHER_MASK) == 0)
            {
                Py_ssize_t kval = _PyLong_CompactValue((PyLongObject *)sub_o);
                Py_hash_t hash = (kval == -1) ? -2 : kval;
                int log2size = dk->dk_log2_size;
                size_t mask = ((size_t)1 << log2size) - 1;
                size_t idx = (size_t)hash & mask;
                Py_ssize_t ix;
                if (log2size < 8) {
                    ix = ((const int8_t *)(dk->dk_indices))[idx];
                }
                else if (log2size < 16) {
                    ix = ((const int16_t *)(dk->dk_indices))[idx];
                }
                else if (log2size < 32) {
                    ix = ((const int32_t *)(dk->dk_indices))[idx];
                }
                else {
                    ix = ((const int64_t *)(dk->dk_indices))[idx];
                }
                if (ix == DKIX_EMPTY) {
                    Py_ssize_t entry_idx = dk->dk_nentries;
                    dk->dk_version = 0;
                    if (log2size < 8) {
                        ((int8_t *)(dk->dk_indices))[idx] = (int8_t)entry_idx;
                    }
                    else if (log2size < 16) {
                        ((int16_t *)(dk->dk_indices))[idx] = (int16_t)entry_idx;
                    }
                    else if (log2size < 32) {
                        ((int32_t *)(dk->dk_indices))[idx] = (int32_t)entry_idx;
                    }
                    else {
                        ((int64_t *)(dk->dk_indices))[idx] = (int64_t)entry_idx;
                    }
                    PyDictKeyEntry *ep = &DK_ENTRIES(dk)[entry_idx];
                    ep->me_key = sub_o;
                    ep->me_value = val_o;
                    ep->me_hash = hash;
                    dk->dk_usable--;
                    dk->dk_nentries = entry_idx + 1;
                    mp->ma_used++;
                    return 0;
                }
                else if (ix >= 0) {
                    PyDictKeyEntry *ep = &DK_ENTRIES(dk)[ix];
                    if (ep->me_key == sub_o ||
                        (ep->me_hash == hash && PyLong_CheckExact(ep->me_key) &&
                         _PyLong_IsCompact((PyLongObject *)ep->me_key) &&
                         _PyLong_CompactValue((PyLongObject *)ep->me_key) == kval))
                    {
                        PyObject *old_val = ep->me_value;
                        if (old_val != NULL) {
                            dk->dk_version = 0;
                            ep->me_value = val_o;
                            if (ep->me_key != sub_o) {
                                _Py_DECREF_SPECIALIZED(sub_o, _PyLong_ExactDealloc);
                            }
                            if (PyLong_CheckExact(old_val)) {
                                _Py_DECREF_SPECIALIZED(old_val, _PyLong_ExactDealloc);
                            }
                            else {
                                Py_DECREF(old_val);
                            }
                            return 0;
                        }
                    }
                }
            }
        }
    }
    return _PyDict_SetItem_Take2((PyDictObject *)dict_o, sub_o, val_o);
}

static inline Py_ALWAYS_INLINE stwodigits
_PyLong_EvalFusedIntOp(stwodigits a, stwodigits b, int op_code)
{
    if (op_code < 3) {
        return op_code == 0 ? (a + b) : (op_code == 1 ? (a - b) : (a * b));
    }
    if (op_code < 5) {
        return op_code == 3 ? (a & b) : (a | b);
    }
    return op_code == 5 ? (a ^ b) : (a >> b);
}

#if PYLONG_BITS_IN_DIGIT == 30 && defined(__SIZEOF_INT128__)
static inline Py_ALWAYS_INLINE __int128
_PyLong_EvalFusedIntOp128(__int128 a, __int128 b, int op_code)
{
    if (op_code < 3) {
        return op_code == 0 ? (a + b) : (op_code == 1 ? (a - b) : (a * b));
    }
    if (op_code < 5) {
        return op_code == 3 ? (a & b) : (a | b);
    }
    return op_code == 5 ? (a ^ b) : (a >> b);
}
#endif

#ifdef _PY_JIT_TEMPLATE_COMPILE
static inline _PyStackRef
_PyCompactLong_BitwiseInPlace_Impl(_PyStackRef *pleft, _PyStackRef *pright,
                                   PyLongObject *a, PyLongObject *b, int oparg,
                                   uint64_t operand0, _PyInterpreterFrame *frame)
{
    return _PyCompactLong_BitwiseInPlace_Stencil(pleft, pright, a, b, oparg, operand0, frame);
}
#else
static inline Py_ALWAYS_INLINE _PyStackRef
_PyCompactLong_BitwiseInPlace_Impl(_PyStackRef *pleft, _PyStackRef *pright,
                                   PyLongObject *a, PyLongObject *b, int oparg,
                                   uint64_t operand0, _PyInterpreterFrame *frame)
{
    if (oparg >= 0x100) {
#if PYLONG_BITS_IN_DIGIT == 30 && defined(__SIZEOF_INT128__)
        if ((oparg & 0xF000) == 0x4000) {
            if (!PyLong_CheckExact((PyObject *)a) || !_PyLong_IsCompact(a)) {
                return PyStackRef_NULL;
            }
            stwodigits n_val = _PyLong_CompactValue(a);
            if (n_val < 2) {
                return _PyLong_FromSTwoDigitsInPlace2(pleft, pright, a, b, n_val);
            }
            if (__builtin_expect(n_val <= 70, 1)) {
                stwodigits f0 = 0;
                stwodigits f1 = 1;
                for (stwodigits k = 2; k <= n_val; k++) {
                    stwodigits nxt = f1 + f0;
                    f0 = f1;
                    f1 = nxt;
                }
                const stwodigits max_2digit = ((stwodigits)1 << (2 * PyLong_SHIFT)) - 1;
                if (__builtin_expect(f1 >= -max_2digit && f1 <= max_2digit, 1)) {
                    return _PyLong_FromSTwoDigitsInPlace2(pleft, pright, a, b, f1);
                }
                return _PyLong_FromInt128InPlace(pleft, pright, a, b, (__int128)f1);
            }
            return PyStackRef_NULL;
        }
        if ((oparg & 0xF000) == 0x2000) {
            PyLongObject *c_obj = (PyLongObject *)PyStackRef_AsPyObjectBorrow(frame->localsplus[operand0 & 0xFF]);
            int op1 = oparg & 0x7;
            int op2 = (oparg >> 3) & 0x7;
            if (__builtin_expect((a->long_value.lv_tag < (3 << _PyLong_NON_SIZE_BITS)) &&
                                 (b->long_value.lv_tag < (3 << _PyLong_NON_SIZE_BITS)) &&
                                 (c_obj->long_value.lv_tag < (3 << _PyLong_NON_SIZE_BITS)), 1)) {
                stwodigits lv = _PyLong_AsSTwoDigits_Fast(a);
                stwodigits rv = _PyLong_AsSTwoDigits_Fast(b);
                stwodigits cv = _PyLong_AsSTwoDigits_Fast(c_obj);
                stwodigits t1 = _PyLong_EvalFusedIntOp(lv, rv, op1);
                stwodigits res = _PyLong_EvalFusedIntOp(t1, cv, op2);
                const stwodigits max_2digit = ((stwodigits)1 << (2 * PyLong_SHIFT)) - 1;
                if (__builtin_expect(res >= -max_2digit && res <= max_2digit, 1)) {
                    return _PyLong_FromSTwoDigitsInPlace2(pleft, pright, a, b, res);
                }
                return _PyLong_FromInt128InPlace(pleft, pright, a, b, (__int128)res);
            }
            __int128 lv = _PyLong_AsInt128_Fast(a);
            __int128 rv = _PyLong_AsInt128_Fast(b);
            __int128 cv = _PyLong_AsInt128_Fast(c_obj);
            __int128 t1 = _PyLong_EvalFusedIntOp128(lv, rv, op1);
            __int128 res = _PyLong_EvalFusedIntOp128(t1, cv, op2);
            return _PyLong_FromInt128InPlace(pleft, pright, a, b, res);
        }
        if (__builtin_expect((a->long_value.lv_tag < (3 << _PyLong_NON_SIZE_BITS)) &&
                             (b->long_value.lv_tag < (3 << _PyLong_NON_SIZE_BITS)), 1)) {
            stwodigits lv = _PyLong_AsSTwoDigits_Fast(a);
            stwodigits rv = _PyLong_AsSTwoDigits_Fast(b);
            int op1 = oparg & 0x7;
            int op2 = (oparg >> 3) & 0x7;
            stwodigits res;
            if ((oparg & 0xF00) == 0x100) {
                stwodigits cv = (stwodigits)(int64_t)operand0;
                stwodigits rhs_val = _PyLong_EvalFusedIntOp(rv, cv, op1);
                res = _PyLong_EvalFusedIntOp(lv, rhs_val, op2);
            }
            else if ((oparg & 0xF00) == 0x200) {
                stwodigits cv = (stwodigits)(int64_t)operand0;
                stwodigits lhs_val = _PyLong_EvalFusedIntOp(lv, rv, op1);
                res = _PyLong_EvalFusedIntOp(lhs_val, cv, op2);
            }
            else if ((oparg & 0xF00) == 0x400) {
                int op3 = (oparg >> 6) & 0x7;
                stwodigits c1 = (stwodigits)(int32_t)(uint32_t)operand0;
                stwodigits c2 = (stwodigits)(int32_t)(uint32_t)(operand0 >> 32);
                stwodigits t1 = _PyLong_EvalFusedIntOp(rv, c1, op1);
                stwodigits t2 = _PyLong_EvalFusedIntOp(t1, c2, op2);
                res = _PyLong_EvalFusedIntOp(lv, t2, op3);
            }
            else if ((oparg & 0xF000) == 0x1000) {
                int op3 = (oparg >> 6) & 0x7;
                int op4 = (oparg >> 9) & 0x7;
                stwodigits c1 = (stwodigits)(int32_t)(uint32_t)operand0;
                stwodigits c2 = (stwodigits)(int32_t)(uint32_t)(operand0 >> 32);
                stwodigits t1 = _PyLong_EvalFusedIntOp(rv, c1, op1);
                stwodigits t2 = _PyLong_EvalFusedIntOp(lv, t1, op2);
                stwodigits t3 = _PyLong_EvalFusedIntOp(rv, c2, op3);
                res = _PyLong_EvalFusedIntOp(t2, t3, op4);
            }
            else {
                int op3 = (oparg >> 6) & 0x7;
                stwodigits c1 = (stwodigits)(int32_t)(uint32_t)operand0;
                stwodigits c2 = (stwodigits)(int32_t)(uint32_t)(operand0 >> 32);
                stwodigits t1 = _PyLong_EvalFusedIntOp(lv, c1, op1);
                stwodigits t2 = _PyLong_EvalFusedIntOp(rv, c2, op2);
                res = _PyLong_EvalFusedIntOp(t1, t2, op3);
            }
            const stwodigits max_2digit = ((stwodigits)1 << (2 * PyLong_SHIFT)) - 1;
            if (__builtin_expect(res >= -max_2digit && res <= max_2digit, 1)) {
                return _PyLong_FromSTwoDigitsInPlace2(pleft, pright, a, b, res);
            }
            return _PyLong_FromInt128InPlace(pleft, pright, a, b, (__int128)res);
        }
        else {
            __int128 lv = _PyLong_AsInt128_Fast(a);
            __int128 rv = _PyLong_AsInt128_Fast(b);
            int op1 = oparg & 0x7;
            int op2 = (oparg >> 3) & 0x7;
            __int128 res;
            if ((oparg & 0xF00) == 0x100) {
                __int128 cv = (__int128)(int64_t)operand0;
                __int128 rhs_val = _PyLong_EvalFusedIntOp128(rv, cv, op1);
                res = _PyLong_EvalFusedIntOp128(lv, rhs_val, op2);
            }
            else if ((oparg & 0xF00) == 0x200) {
                __int128 cv = (__int128)(int64_t)operand0;
                __int128 lhs_val = _PyLong_EvalFusedIntOp128(lv, rv, op1);
                res = _PyLong_EvalFusedIntOp128(lhs_val, cv, op2);
            }
            else if ((oparg & 0xF00) == 0x400) {
                int op3 = (oparg >> 6) & 0x7;
                __int128 c1 = (__int128)(int32_t)(uint32_t)operand0;
                __int128 c2 = (__int128)(int32_t)(uint32_t)(operand0 >> 32);
                __int128 t1 = _PyLong_EvalFusedIntOp128(rv, c1, op1);
                __int128 t2 = _PyLong_EvalFusedIntOp128(t1, c2, op2);
                res = _PyLong_EvalFusedIntOp128(lv, t2, op3);
            }
            else if ((oparg & 0xF000) == 0x1000) {
                int op3 = (oparg >> 6) & 0x7;
                int op4 = (oparg >> 9) & 0x7;
                __int128 c1 = (__int128)(int32_t)(uint32_t)operand0;
                __int128 c2 = (__int128)(int32_t)(uint32_t)(operand0 >> 32);
                __int128 t1 = _PyLong_EvalFusedIntOp128(rv, c1, op1);
                __int128 t2 = _PyLong_EvalFusedIntOp128(lv, t1, op2);
                __int128 t3 = _PyLong_EvalFusedIntOp128(rv, c2, op3);
                res = _PyLong_EvalFusedIntOp128(t2, t3, op4);
            }
            else {
                int op3 = (oparg >> 6) & 0x7;
                __int128 c1 = (__int128)(int32_t)(uint32_t)operand0;
                __int128 c2 = (__int128)(int32_t)(uint32_t)(operand0 >> 32);
                __int128 t1 = _PyLong_EvalFusedIntOp128(lv, c1, op1);
                __int128 t2 = _PyLong_EvalFusedIntOp128(rv, c2, op2);
                res = _PyLong_EvalFusedIntOp128(t1, t2, op3);
            }
            return _PyLong_FromInt128InPlace(pleft, pright, a, b, res);
        }
#else
        stwodigits lv = _PyLong_AsSTwoDigits_Fast(a);
        stwodigits rv = _PyLong_AsSTwoDigits_Fast(b);
        stwodigits cv = (stwodigits)(int64_t)operand0;
        int op1 = oparg & 0x7;
        int op2 = (oparg >> 3) & 0x7;
        stwodigits res;
        if (oparg & 0x100) {
            stwodigits rhs_val = _PyLong_EvalFusedIntOp(rv, cv, op1);
            res = _PyLong_EvalFusedIntOp(lv, rhs_val, op2);
        }
        else {
            stwodigits lhs_val = _PyLong_EvalFusedIntOp(lv, rv, op1);
            res = _PyLong_EvalFusedIntOp(lhs_val, cv, op2);
        }
        return _PyLong_FromSTwoDigitsInPlace2(pleft, pright, a, b, res);
#endif
    }
    if (_PyLong_BothAreCompact(a, b)) {
        if (oparg == NB_AND || oparg == NB_INPLACE_AND) {
            return _PyLong_FromSTwoDigitsInPlace2(
                pleft, pright, a, b,
                (stwodigits)(_PyLong_CompactValue(a) & _PyLong_CompactValue(b)));
        }
        if (oparg == NB_OR || oparg == NB_INPLACE_OR) {
            return _PyLong_FromSTwoDigitsInPlace2(
                pleft, pright, a, b,
                (stwodigits)(_PyLong_CompactValue(a) | _PyLong_CompactValue(b)));
        }
        if (oparg == NB_XOR || oparg == NB_INPLACE_XOR) {
            return _PyLong_FromSTwoDigitsInPlace2(
                pleft, pright, a, b,
                (stwodigits)(_PyLong_CompactValue(a) ^ _PyLong_CompactValue(b)));
        }
        if (oparg == NB_LSHIFT || oparg == NB_INPLACE_LSHIFT) {
            Py_ssize_t rval = _PyLong_CompactValue(b);
            if (__builtin_expect((size_t)rval < PyLong_SHIFT, 1)) {
                return _PyLong_FromSTwoDigitsInPlace2(
                    pleft, pright, a, b,
                    (stwodigits)_PyLong_CompactValue(a) << rval);
            }
        }
        if (oparg == NB_RSHIFT || oparg == NB_INPLACE_RSHIFT) {
            Py_ssize_t rval = _PyLong_CompactValue(b);
            if (__builtin_expect((size_t)rval < PyLong_SHIFT, 1)) {
                return _PyLong_FromSTwoDigitsInPlace2(
                    pleft, pright, a, b,
                    (stwodigits)(_PyLong_CompactValue(a) >> rval));
            }
            return _PyLong_FromSTwoDigitsInPlace2(
                pleft, pright, a, b,
                _PyLong_CompactValue(a) < 0 ? -1 : 0);
        }
        if (oparg == NB_FLOOR_DIVIDE || oparg == NB_INPLACE_FLOOR_DIVIDE) {
            stwodigits lhs_val = (stwodigits)_PyLong_CompactValue(a);
            stwodigits rhs_val = (stwodigits)_PyLong_CompactValue(b);
            stwodigits q = lhs_val / rhs_val;
            stwodigits r = lhs_val % rhs_val;
            if (r != 0 && ((lhs_val ^ rhs_val) < 0)) {
                q--;
            }
            return _PyLong_FromSTwoDigitsInPlace2(pleft, pright, a, b, q);
        }
        if (oparg == NB_REMAINDER || oparg == NB_INPLACE_REMAINDER) {
            stwodigits lhs_val = (stwodigits)_PyLong_CompactValue(a);
            stwodigits rhs_val = (stwodigits)_PyLong_CompactValue(b);
            stwodigits rval = lhs_val % rhs_val;
            if (rval != 0 && ((lhs_val ^ rhs_val) < 0)) {
                rval += rhs_val;
            }
            return _PyLong_FromSTwoDigitsInPlace2(pleft, pright, a, b, rval);
        }
    }
    if (__builtin_expect((a->long_value.lv_tag < (3 << _PyLong_NON_SIZE_BITS)) &&
                         (b->long_value.lv_tag < (3 << _PyLong_NON_SIZE_BITS)), 1)) {
        stwodigits lhs_val = _PyLong_AsSTwoDigits_Fast(a);
        stwodigits rhs_val = _PyLong_AsSTwoDigits_Fast(b);
        if (oparg == NB_AND || oparg == NB_INPLACE_AND) {
            return _PyLong_FromSTwoDigitsInPlace2(pleft, pright, a, b, lhs_val & rhs_val);
        }
        if (oparg == NB_OR || oparg == NB_INPLACE_OR) {
            return _PyLong_FromSTwoDigitsInPlace2(pleft, pright, a, b, lhs_val | rhs_val);
        }
        if (oparg == NB_XOR || oparg == NB_INPLACE_XOR) {
            return _PyLong_FromSTwoDigitsInPlace2(pleft, pright, a, b, lhs_val ^ rhs_val);
        }
#if PYLONG_BITS_IN_DIGIT == 30 && defined(__SIZEOF_INT128__)
        if (oparg == NB_LSHIFT || oparg == NB_INPLACE_LSHIFT) {
            if (__builtin_expect((uint64_t)rhs_val < 2 * PyLong_SHIFT, 1)) {
                __int128 sh_res = (__int128)lhs_val << rhs_val;
                const stwodigits max_2digit = ((stwodigits)1 << (2 * PyLong_SHIFT)) - 1;
                if (sh_res >= -max_2digit && sh_res <= max_2digit) {
                    return _PyLong_FromSTwoDigitsInPlace2(pleft, pright, a, b, (stwodigits)sh_res);
                }
                return _PyLong_FromInt128InPlace(pleft, pright, a, b, sh_res);
            }
        }
#endif
        if (oparg == NB_RSHIFT || oparg == NB_INPLACE_RSHIFT) {
            if (__builtin_expect((uint64_t)rhs_val < 2 * PyLong_SHIFT, 1)) {
                return _PyLong_FromSTwoDigitsInPlace2(pleft, pright, a, b, lhs_val >> rhs_val);
            }
            return _PyLong_FromSTwoDigitsInPlace2(pleft, pright, a, b, lhs_val < 0 ? -1 : 0);
        }
        if (oparg == NB_FLOOR_DIVIDE || oparg == NB_INPLACE_FLOOR_DIVIDE) {
            stwodigits q = lhs_val / rhs_val;
            stwodigits r = lhs_val % rhs_val;
            if (r != 0 && ((lhs_val ^ rhs_val) < 0)) {
                q--;
            }
            return _PyLong_FromSTwoDigitsInPlace2(pleft, pright, a, b, q);
        }
        stwodigits rval = lhs_val % rhs_val;
        if (rval != 0 && ((lhs_val ^ rhs_val) < 0)) {
            rval += rhs_val;
        }
        return _PyLong_FromSTwoDigitsInPlace2(pleft, pright, a, b, rval);
    }
#if PYLONG_BITS_IN_DIGIT == 30 && defined(__SIZEOF_INT128__)
    __int128 lhs_val = _PyLong_AsInt128_Fast(a);
    __int128 rhs_val = _PyLong_AsInt128_Fast(b);
    if (oparg == NB_AND || oparg == NB_INPLACE_AND) {
        return _PyLong_FromInt128InPlace(pleft, pright, a, b, lhs_val & rhs_val);
    }
    if (oparg == NB_OR || oparg == NB_INPLACE_OR) {
        return _PyLong_FromInt128InPlace(pleft, pright, a, b, lhs_val | rhs_val);
    }
    if (oparg == NB_XOR || oparg == NB_INPLACE_XOR) {
        return _PyLong_FromInt128InPlace(pleft, pright, a, b, lhs_val ^ rhs_val);
    }
    if (oparg == NB_RSHIFT || oparg == NB_INPLACE_RSHIFT) {
        if (__builtin_expect(rhs_val >= 0 && rhs_val < 4 * PyLong_SHIFT, 1)) {
            return _PyLong_FromInt128InPlace(pleft, pright, a, b, lhs_val >> rhs_val);
        }
        return _PyLong_FromSTwoDigitsInPlace2(pleft, pright, a, b, lhs_val < 0 ? -1 : 0);
    }
    if (oparg == NB_FLOOR_DIVIDE || oparg == NB_INPLACE_FLOOR_DIVIDE) {
        __int128 q = lhs_val / rhs_val;
        __int128 r = lhs_val % rhs_val;
        if (r != 0 && ((lhs_val ^ rhs_val) < 0)) {
            q--;
        }
        return _PyLong_FromInt128InPlace(pleft, pright, a, b, q);
    }
    __int128 rval = lhs_val % rhs_val;
    if (rval != 0 && ((lhs_val ^ rhs_val) < 0)) {
        rval += rhs_val;
    }
    return _PyLong_FromInt128InPlace(pleft, pright, a, b, rval);
#else
    Py_UNREACHABLE();
#endif
}
#endif /* _PY_JIT_TEMPLATE_COMPILE */

static inline Py_ALWAYS_INLINE _PyStackRef
_PyFloat_MixedArithInPlace(_PyStackRef *pleft, _PyStackRef *pright,
                           PyObject *left_o, PyObject *right_o, int oparg)
{
    if (PyFloat_CheckExact(left_o)) {
        double lval = ((PyFloatObject *)left_o)->ob_fval;
#if PYLONG_BITS_IN_DIGIT == 30 && defined(__SIZEOF_INT128__)
        double rval = (((PyLongObject *)right_o)->long_value.lv_tag < (3 << _PyLong_NON_SIZE_BITS))
                      ? (double)_PyLong_AsSTwoDigits_Fast((PyLongObject *)right_o)
                      : (double)_PyLong_AsInt128_Fast((PyLongObject *)right_o);
#else
        double rval = (double)_PyLong_AsSTwoDigits_Fast((PyLongObject *)right_o);
#endif
        double dres = (oparg == NB_MULTIPLY || oparg == NB_INPLACE_MULTIPLY) ? (lval * rval) :
                      (oparg == NB_ADD || oparg == NB_INPLACE_ADD) ? (lval + rval) : (lval - rval);
        if (PyStackRef_RefcountOnObject(*pleft) &&
            _PyObject_IsUniquelyReferenced(left_o))
        {
            ((PyFloatObject *)left_o)->ob_fval = dres;
            _PyStackRef res = *pleft;
            *pleft = PyStackRef_FromPyObjectBorrow(left_o);
            return res;
        }
        PyObject *f = _PyFloat_FromDouble_Fast(dres);
        return PyStackRef_FromPyObjectSteal(f);
    }
    else {
#if PYLONG_BITS_IN_DIGIT == 30 && defined(__SIZEOF_INT128__)
        double lval = (((PyLongObject *)left_o)->long_value.lv_tag < (3 << _PyLong_NON_SIZE_BITS))
                      ? (double)_PyLong_AsSTwoDigits_Fast((PyLongObject *)left_o)
                      : (double)_PyLong_AsInt128_Fast((PyLongObject *)left_o);
#else
        double lval = (double)_PyLong_AsSTwoDigits_Fast((PyLongObject *)left_o);
#endif
        double rval = ((PyFloatObject *)right_o)->ob_fval;
        double dres = (oparg == NB_MULTIPLY || oparg == NB_INPLACE_MULTIPLY) ? (lval * rval) :
                      (oparg == NB_ADD || oparg == NB_INPLACE_ADD) ? (lval + rval) : (lval - rval);
        if (PyStackRef_RefcountOnObject(*pright) &&
            _PyObject_IsUniquelyReferenced(right_o))
        {
            ((PyFloatObject *)right_o)->ob_fval = dres;
            _PyStackRef res = *pright;
            *pright = PyStackRef_FromPyObjectBorrow(right_o);
            return res;
        }
        PyObject *f = _PyFloat_FromDouble_Fast(dres);
        return PyStackRef_FromPyObjectSteal(f);
    }
}

#ifdef _PY_JIT_TEMPLATE_COMPILE
static inline _PyStackRef
_PyEval_BinaryOpExtendFast(_PyBinaryOpSpecializationDescr *d,
                           _PyStackRef *pleft, _PyStackRef *pright,
                           PyObject *left_o, PyObject *right_o, int oparg)
{
    return _PyEval_BinaryOpExtendFast_Stencil((void *)d, pleft, pright, left_o, right_o, oparg);
}
#else
static inline Py_ALWAYS_INLINE _PyStackRef
_PyEval_BinaryOpExtendFast(_PyBinaryOpSpecializationDescr *d,
                           _PyStackRef *pleft, _PyStackRef *pright,
                           PyObject *left_o, PyObject *right_o, int oparg)
{
    if (_Py_dotnet11_opt_enabled &&
        PyLong_CheckExact(left_o) && PyLong_CheckExact(right_o) &&
        (((PyLongObject *)left_o)->long_value.lv_tag < (3 << _PyLong_NON_SIZE_BITS)) &&
        (((PyLongObject *)right_o)->long_value.lv_tag < (3 << _PyLong_NON_SIZE_BITS)))
    {
        PyLongObject *a = (PyLongObject *)left_o;
        PyLongObject *b = (PyLongObject *)right_o;
        if (oparg == NB_ADD || oparg == NB_INPLACE_ADD) {
            return _PyCompactLong_AddInPlace(pleft, pright, a, b);
        }
        if (oparg == NB_SUBTRACT || oparg == NB_INPLACE_SUBTRACT) {
            return _PyCompactLong_SubtractInPlace(pleft, pright, a, b);
        }
        if (oparg == NB_MULTIPLY || oparg == NB_INPLACE_MULTIPLY) {
            return _PyCompactLong_MultiplyInPlace(pleft, pright, a, b);
        }
        if (oparg == NB_AND || oparg == NB_INPLACE_AND ||
            oparg == NB_OR || oparg == NB_INPLACE_OR ||
            oparg == NB_XOR || oparg == NB_INPLACE_XOR)
        {
            return _PyCompactLong_BitwiseInPlace_Impl(pleft, pright, a, b, oparg, 0, NULL);
        }
        if (oparg == NB_LSHIFT || oparg == NB_INPLACE_LSHIFT ||
            oparg == NB_RSHIFT || oparg == NB_INPLACE_RSHIFT)
        {
            stwodigits rval = _PyLong_AsSTwoDigits_Fast(b);
            if (__builtin_expect(rval >= 0 && rval < 2 * PyLong_SHIFT, 1)) {
                return _PyCompactLong_BitwiseInPlace_Impl(pleft, pright, a, b, oparg, 0, NULL);
            }
        }
        if ((oparg == NB_FLOOR_DIVIDE || oparg == NB_INPLACE_FLOOR_DIVIDE ||
             oparg == NB_REMAINDER || oparg == NB_INPLACE_REMAINDER) &&
            !_PyLong_IsZero(b))
        {
            return _PyCompactLong_BitwiseInPlace_Impl(pleft, pright, a, b, oparg, 0, NULL);
        }
    }
    else if ((oparg == NB_MULTIPLY || oparg == NB_INPLACE_MULTIPLY ||
              oparg == NB_ADD || oparg == NB_INPLACE_ADD ||
              oparg == NB_SUBTRACT || oparg == NB_INPLACE_SUBTRACT) &&
             ((PyLong_CheckExact(left_o) && _PyLong_IsCompact((PyLongObject *)left_o) &&
               PyFloat_CheckExact(right_o)) ||
              (PyFloat_CheckExact(left_o) &&
               PyLong_CheckExact(right_o) && _PyLong_IsCompact((PyLongObject *)right_o))))
    {
        return _PyFloat_MixedArithInPlace(pleft, pright, left_o, right_o, oparg);
    }
    else if (d->result_type == &PyComplex_Type &&
             (oparg == NB_ADD || oparg == NB_INPLACE_ADD ||
              oparg == NB_SUBTRACT || oparg == NB_INPLACE_SUBTRACT ||
              oparg == NB_MULTIPLY || oparg == NB_INPLACE_MULTIPLY))
    {
        Py_complex r;
        if (PyComplex_CheckExact(left_o) && PyComplex_CheckExact(right_o)) {
            Py_complex a = ((PyComplexObject *)left_o)->cval;
            Py_complex b = ((PyComplexObject *)right_o)->cval;
            if (oparg == NB_ADD || oparg == NB_INPLACE_ADD) {
                r.real = a.real + b.real;
                r.imag = a.imag + b.imag;
            }
            else if (oparg == NB_SUBTRACT || oparg == NB_INPLACE_SUBTRACT) {
                r.real = a.real - b.real;
                r.imag = a.imag - b.imag;
            }
            else {
                r = _Py_c_prod(a, b);
            }
        }
        else if (PyComplex_CheckExact(left_o) && PyFloat_CheckExact(right_o)) {
            Py_complex a = ((PyComplexObject *)left_o)->cval;
            double b = PyFloat_AS_DOUBLE(right_o);
            if (oparg == NB_ADD || oparg == NB_INPLACE_ADD) {
                r.real = a.real + b;
                r.imag = a.imag;
            }
            else if (oparg == NB_SUBTRACT || oparg == NB_INPLACE_SUBTRACT) {
                r.real = a.real - b;
                r.imag = a.imag;
            }
            else {
                r.real = a.real * b;
                r.imag = a.imag * b;
            }
        }
        else {
            double a = PyFloat_AS_DOUBLE(left_o);
            Py_complex b = ((PyComplexObject *)right_o)->cval;
            if (oparg == NB_ADD || oparg == NB_INPLACE_ADD) {
                r.real = a + b.real;
                r.imag = b.imag;
            }
            else if (oparg == NB_SUBTRACT || oparg == NB_INPLACE_SUBTRACT) {
                r.real = a - b.real;
                r.imag = -b.imag;
            }
            else {
                r.real = a * b.real;
                r.imag = a * b.imag;
            }
        }
        if (PyComplex_CheckExact(left_o) &&
            PyStackRef_RefcountOnObject(*pleft) &&
            _PyObject_IsUniquelyReferenced(left_o))
        {
            ((PyComplexObject *)left_o)->cval = r;
            _PyStackRef res = *pleft;
            *pleft = PyStackRef_FromPyObjectBorrow(left_o);
            return res;
        }
        if (PyComplex_CheckExact(right_o) &&
            PyStackRef_RefcountOnObject(*pright) &&
            _PyObject_IsUniquelyReferenced(right_o))
        {
            ((PyComplexObject *)right_o)->cval = r;
            _PyStackRef res = *pright;
            *pright = PyStackRef_FromPyObjectBorrow(right_o);
            return res;
        }
        PyComplexObject *op = _Py_FREELIST_POP(PyComplexObject, complexes);
        if (__builtin_expect(op != NULL, 1)) {
            op->cval = r;
            return PyStackRef_FromPyObjectSteal((PyObject *)op);
        }
        PyObject *c_obj = PyComplex_FromCComplex(r);
        if (c_obj == NULL) {
            return PyStackRef_NULL;
        }
        return PyStackRef_FromPyObjectSteal(c_obj);
    }
    if (d->result_unique == 2) {
        return _PyEval_InlineMathExec(pleft, pright, left_o, right_o, oparg);
    }
    if (d->result_unique == 3) {
        return _PyEval_InlineGetItemExec(pleft, pright, left_o, right_o);
    }
    if (d->result_unique == 4) {
        if (_Py_mpmath_opt_enabled) {
            int can_l = PyStackRef_RefcountOnObject(*pleft) && _PyObject_IsUniquelyReferenced(left_o);
            int can_r = PyStackRef_RefcountOnObject(*pright) && _PyObject_IsUniquelyReferenced(right_o);
            int reused = 0;
            PyObject *mp_res = _PyEval_TryFastMpmathBinOpInPlace(
                left_o, right_o, oparg, can_l, can_r, &reused);
            if (mp_res != NULL) {
                if (reused == 1) {
                    _PyStackRef res = *pleft;
                    *pleft = PyStackRef_FromPyObjectBorrow(left_o);
                    return res;
                }
                if (reused == 2) {
                    _PyStackRef res = *pright;
                    *pright = PyStackRef_FromPyObjectBorrow(right_o);
                    return res;
                }
                return PyStackRef_FromPyObjectSteal(mp_res);
            }
            if (_PyErr_Occurred(_PyThreadState_GET())) {
                return PyStackRef_NULL;
            }
        }
        return _PyEval_FallbackBinaryOp(left_o, right_o, oparg);
    }
    if (d->result_unique == 5) {
        if (_Py_pyparsing_opt_enabled) {
            PyObject *pp_res = _PyEval_TryFastPyparsingBinOp(left_o, right_o, oparg);
            if (pp_res != NULL) {
                return PyStackRef_FromPyObjectSteal(pp_res);
            }
            if (_PyErr_Occurred(_PyThreadState_GET())) {
                return PyStackRef_NULL;
            }
        }
        return _PyEval_FallbackBinaryOp(left_o, right_o, oparg);
    }
    PyObject *res_o = d->action(left_o, right_o);
    if (res_o == NULL) {
        return PyStackRef_NULL;
    }
    assert(d->result_type == NULL || Py_TYPE(res_o) == d->result_type);
    assert(!d->result_unique || Py_REFCNT(res_o) == 1 || _Py_IsImmortal(res_o));
    assert(!PyFloat_CheckExact(res_o) || Py_REFCNT(res_o) == 1);
    return PyStackRef_FromPyObjectSteal(res_o);
}
#endif /* _PY_JIT_TEMPLATE_COMPILE */

#define _PyCompactLong_BitwiseInPlace(pleft, pright, a, b, oparg) \
    _PyCompactLong_BitwiseInPlace_Impl((pleft), (pright), (a), (b), (oparg), CURRENT_OPERAND0_64(), frame)

#ifdef _PY_JIT_TEMPLATE_COMPILE
static inline _PyStackRef
_PyEval_BinaryOpInPlace(_PyStackRef *plhs, _PyStackRef *prhs,
                        PyObject *lhs_o, PyObject *rhs_o, int oparg)
{
    return _PyEval_BinaryOpInPlace_Stencil(plhs, prhs, lhs_o, rhs_o, oparg);
}
#else
static inline Py_ALWAYS_INLINE _PyStackRef
_PyEval_BinaryOpInPlace(_PyStackRef *plhs, _PyStackRef *prhs,
                        PyObject *lhs_o, PyObject *rhs_o, int oparg)
{
    if (_Py_mpmath_opt_enabled && !PyFloat_CheckExact(lhs_o) && !PyLong_CheckExact(lhs_o)) {
        int can_l = PyStackRef_RefcountOnObject(*plhs) && _PyObject_IsUniquelyReferenced(lhs_o);
        int can_r = PyStackRef_RefcountOnObject(*prhs) && _PyObject_IsUniquelyReferenced(rhs_o);
        int reused = 0;
        PyObject *mp_res = _PyEval_TryFastMpmathBinOpInPlace(
            lhs_o, rhs_o, oparg, can_l, can_r, &reused);
        if (mp_res != NULL) {
            if (reused == 1) {
                _PyStackRef res = *plhs;
                *plhs = PyStackRef_FromPyObjectBorrow(lhs_o);
                return res;
            }
            if (reused == 2) {
                _PyStackRef res = *prhs;
                *prhs = PyStackRef_FromPyObjectBorrow(rhs_o);
                return res;
            }
            return PyStackRef_FromPyObjectSteal(mp_res);
        }
        if (_PyErr_Occurred(_PyThreadState_GET())) {
            return PyStackRef_NULL;
        }
    }
    if (_Py_pyparsing_opt_enabled && !PyFloat_CheckExact(lhs_o) && !PyLong_CheckExact(lhs_o) && !PyUnicode_CheckExact(lhs_o)) {
        PyObject *pp_res = _PyEval_TryFastPyparsingBinOp(lhs_o, rhs_o, oparg);
        if (pp_res != NULL) {
            return PyStackRef_FromPyObjectSteal(pp_res);
        }
        if (_PyErr_Occurred(_PyThreadState_GET())) {
            return PyStackRef_NULL;
        }
    }
    if (_Py_lang_opt_enabled &&
        ((PyFloat_CheckExact(lhs_o) && _PyLong_CheckExactAndCompact(rhs_o)) ||
         (_PyLong_CheckExactAndCompact(lhs_o) && PyFloat_CheckExact(rhs_o))))
    {
        int lhs_is_float = PyFloat_CheckExact(lhs_o);
        double da = lhs_is_float
            ? ((PyFloatObject *)lhs_o)->ob_fval
            : (double)_PyLong_CompactValue((PyLongObject *)lhs_o);
        double db = lhs_is_float
            ? (double)_PyLong_CompactValue((PyLongObject *)rhs_o)
            : ((PyFloatObject *)rhs_o)->ob_fval;
        double dres;
        int matched = 1;
        switch (oparg) {
            case NB_ADD:
            case NB_INPLACE_ADD:
                dres = da + db;
                break;
            case NB_SUBTRACT:
            case NB_INPLACE_SUBTRACT:
                dres = da - db;
                break;
            case NB_MULTIPLY:
            case NB_INPLACE_MULTIPLY:
                dres = da * db;
                break;
            case NB_TRUE_DIVIDE:
            case NB_INPLACE_TRUE_DIVIDE:
                if (__builtin_expect(db != 0.0, 1)) {
                    dres = da / db;
                }
                else {
                    matched = 0;
                }
                break;
            default:
                matched = 0;
                break;
        }
        if (matched) {
            if (lhs_is_float && PyStackRef_RefcountOnObject(*plhs) &&
                _PyObject_IsUniquelyReferenced(lhs_o))
            {
                ((PyFloatObject *)lhs_o)->ob_fval = dres;
                _PyStackRef res = *plhs;
                *plhs = PyStackRef_FromPyObjectBorrow(lhs_o);
                return res;
            }
            if (!lhs_is_float && PyStackRef_RefcountOnObject(*prhs) &&
                _PyObject_IsUniquelyReferenced(rhs_o))
            {
                ((PyFloatObject *)rhs_o)->ob_fval = dres;
                _PyStackRef res = *prhs;
                *prhs = PyStackRef_FromPyObjectBorrow(rhs_o);
                return res;
            }
            PyObject *d = _PyFloat_FromDouble_Fast(dres);
            if (d == NULL) {
                return PyStackRef_NULL;
            }
            return PyStackRef_FromPyObjectSteal(d);
        }
    }
    if ((oparg == NB_TRUE_DIVIDE || oparg == NB_INPLACE_TRUE_DIVIDE) &&
        PyFloat_CheckExact(lhs_o) && PyFloat_CheckExact(rhs_o))
    {
        double rval = ((PyFloatObject *)rhs_o)->ob_fval;
        if (__builtin_expect(rval != 0.0, 1)) {
            double dres = ((PyFloatObject *)lhs_o)->ob_fval / rval;
            if (PyStackRef_RefcountOnObject(*plhs) &&
                _PyObject_IsUniquelyReferenced(lhs_o))
            {
                ((PyFloatObject *)lhs_o)->ob_fval = dres;
                _PyStackRef res = *plhs;
                *plhs = PyStackRef_FromPyObjectBorrow(lhs_o);
                return res;
            }
            if (PyStackRef_RefcountOnObject(*prhs) &&
                _PyObject_IsUniquelyReferenced(rhs_o))
            {
                ((PyFloatObject *)rhs_o)->ob_fval = dres;
                _PyStackRef res = *prhs;
                *prhs = PyStackRef_FromPyObjectBorrow(rhs_o);
                return res;
            }
            PyObject *d = _PyFloat_FromDouble_Fast(dres);
            if (d == NULL) {
                return PyStackRef_NULL;
            }
            return PyStackRef_FromPyObjectSteal(d);
        }
    }
    if (_Py_dotnet11_opt_enabled &&
        PyLong_CheckExact(lhs_o) && PyLong_CheckExact(rhs_o) &&
        (((PyLongObject *)lhs_o)->long_value.lv_tag < (3 << _PyLong_NON_SIZE_BITS)) &&
        (((PyLongObject *)rhs_o)->long_value.lv_tag < (3 << _PyLong_NON_SIZE_BITS)))
    {
        PyLongObject *a = (PyLongObject *)lhs_o;
        PyLongObject *b = (PyLongObject *)rhs_o;
        if (oparg == NB_ADD || oparg == NB_INPLACE_ADD) {
            return _PyCompactLong_AddInPlace(plhs, prhs, a, b);
        }
        if (oparg == NB_SUBTRACT || oparg == NB_INPLACE_SUBTRACT) {
            return _PyCompactLong_SubtractInPlace(plhs, prhs, a, b);
        }
        if (oparg == NB_MULTIPLY || oparg == NB_INPLACE_MULTIPLY) {
            return _PyCompactLong_MultiplyInPlace(plhs, prhs, a, b);
        }
        if (oparg == NB_AND || oparg == NB_INPLACE_AND ||
            oparg == NB_OR || oparg == NB_INPLACE_OR ||
            oparg == NB_XOR || oparg == NB_INPLACE_XOR)
        {
            return _PyCompactLong_BitwiseInPlace_Impl(plhs, prhs, a, b, oparg, 0, NULL);
        }
        if (oparg == NB_LSHIFT || oparg == NB_INPLACE_LSHIFT ||
            oparg == NB_RSHIFT || oparg == NB_INPLACE_RSHIFT)
        {
            stwodigits rval = _PyLong_AsSTwoDigits_Fast(b);
            if (__builtin_expect(rval >= 0 && rval < 2 * PyLong_SHIFT, 1)) {
                return _PyCompactLong_BitwiseInPlace_Impl(plhs, prhs, a, b, oparg, 0, NULL);
            }
        }
        if ((oparg == NB_FLOOR_DIVIDE || oparg == NB_INPLACE_FLOOR_DIVIDE ||
             oparg == NB_REMAINDER || oparg == NB_INPLACE_REMAINDER) &&
            !_PyLong_IsZero(b))
        {
            return _PyCompactLong_BitwiseInPlace_Impl(plhs, prhs, a, b, oparg, 0, NULL);
        }
    }
    PyObject *res_o = _PyEval_BinaryOps[oparg](lhs_o, rhs_o);
    if (res_o == NULL) {
        return PyStackRef_NULL;
    }
    return PyStackRef_FromPyObjectSteal(res_o);
}
#endif /* _PY_JIT_TEMPLATE_COMPILE */

static inline Py_ALWAYS_INLINE void
_PyEval_FrameClearAndPopFast(PyThreadState *tstate, _PyInterpreterFrame *dying)
{
    _PyEval_FlushBinOpFreeInst();
    if (__builtin_expect(
            dying->owner == FRAME_OWNED_BY_THREAD &&
            FT_ATOMIC_LOAD_PTR_RELAXED(dying->frame_obj) == NULL &&
            dying->f_locals == NULL &&
            (PyObject **)dying != &tstate->datastack_chunk->data[0], 1))
    {
        _PyThreadState_UpdateLastProfiledFrame(tstate, dying, tstate->current_frame);
        assert((PyObject **)dying + _PyFrame_GetCode(dying)->co_framesize ==
               tstate->datastack_top);
        assert(_PyThreadState_GET()->current_frame != dying);
        assert(dying->stackpointer != NULL);
        _PyStackRef *sp = dying->stackpointer;
        _PyStackRef *locals = dying->localsplus;
        dying->stackpointer = locals;
        while (sp > locals) {
            sp--;
            PyStackRef_XCLOSE(*sp);
        }
        PyStackRef_CLOSE(dying->f_funcobj);
        PyStackRef_CLOSE(dying->f_executable);
        assert(tstate->datastack_top >= (PyObject **)dying);
        tstate->datastack_top = (PyObject **)dying;
        return;
    }
    _PyEval_FrameClearAndPop(tstate, dying);
}

static inline Py_ALWAYS_INLINE uint32_t
_PyCode_GetStrictSig(PyCodeObject *co)
{
    uintptr_t extra = (uintptr_t)co->co_extra;
    return (extra & 1) ? (uint32_t)extra : 0;
}

static inline Py_ALWAYS_INLINE int
_PyEval_StrictTagCheck(_PyStackRef ref, uint32_t tag)
{
    PyObject *obj = PyStackRef_AsPyObjectBorrow(ref);
    switch (tag) {
        case 1: return Py_TYPE(obj) != &PyLong_Type;
        case 2: return Py_TYPE(obj) != &PyFloat_Type;
        case 3: return Py_TYPE(obj) != &PyUnicode_Type;
        case 4: return Py_TYPE(obj) != &PyBool_Type;
        case 5: return obj != Py_None;
        case 6: return Py_TYPE(obj) != &PyList_Type;
        case 7: return Py_TYPE(obj) != &PyDict_Type;
        default: return 0;
    }
}

static inline const char *
_PyEval_StrictTagName(uint32_t tag)
{
    switch (tag) {
        case 1: return "int";
        case 2: return "float";
        case 3: return "str";
        case 4: return "bool";
        case 5: return "None";
        case 6: return "list";
        case 7: return "dict";
        default: return "object";
    }
}

static inline Py_ALWAYS_INLINE int
_PyEval_StrictParamsCheck(_PyInterpreterFrame *frame)
{
    uint32_t sig = _PyCode_GetStrictSig(_PyFrame_GetCode(frame));
    if (sig > 0x1F) {
        uint32_t param_tags = sig >> 5;
        _PyStackRef *locals = frame->localsplus;
        int i = 0;
        while (param_tags != 0) {
            uint32_t tag = param_tags & 0x7;
            if (tag != 0 && __builtin_expect(_PyEval_StrictTagCheck(locals[i], tag), 0)) {
                return 1;
            }
            param_tags >>= 3;
            i++;
        }
    }
    return 0;
}

#if _Py_TIER2
#define _PyEval_IsJitTracing() IS_JIT_TRACING()
#else
#define _PyEval_IsJitTracing() 0
#endif

static inline Py_ALWAYS_INLINE int
_PyEval_CanFastStructInit(PyTypeObject *tp, PyFunctionObject *init_func,
                          _PyStackRef *args, int oparg)
{
    uint32_t tp_ver = tp->tp_version_tag;
    if (oparg <= 0 || oparg > 8 || tp->tp_dictoffset != 0 || tp_ver == 0) {
        return 0;
    }
    PyCodeObject *co = (PyCodeObject *)init_func->func_code;
    if (co->co_argcount != oparg + 1 ||
        (co->co_flags & (CO_VARKEYWORDS | CO_VARARGS | CO_GENERATOR | CO_COROUTINE | CO_ASYNC_GENERATOR)) != 0 ||
        co->co_kwonlyargcount != 0)
    {
        return 0;
    }
    _Py_CODEUNIT *ic = _PyCode_CODE(co);
    if (ic[0].op.code != RESUME_CHECK &&
        ic[0].op.code != RESUME_CHECK_JIT &&
        ic[0].op.code != ENTER_EXECUTOR)
    {
        return 0;
    }
    _Py_CODEUNIT ret_const = ic[2 + oparg * 6];
    if (ic[3 + oparg * 6].op.code != RETURN_VALUE ||
        !((ret_const.op.code == LOAD_COMMON_CONSTANT && ret_const.op.arg == CONSTANT_NONE) ||
          (ret_const.op.code == LOAD_CONST &&
           PyTuple_GET_ITEM(co->co_consts, ret_const.op.arg) == Py_None)))
    {
        return 0;
    }
    uint32_t sig = _PyCode_GetStrictSig(co);
    uint32_t param_tags = (sig > 0x1F) ? (sig >> 8) : 0;
    for (int k = 0; k < oparg; k++) {
        _Py_CODEUNIT load_op = ic[2 + k * 6];
        _Py_CODEUNIT store_op = ic[3 + k * 6];
        if (load_op.op.code != LOAD_FAST_BORROW_LOAD_FAST_BORROW ||
            load_op.op.arg != (((k + 1) << 4) | 0) ||
            store_op.op.code != STORE_ATTR_SLOT)
        {
            return 0;
        }
        _PyAttrCache *attr_cache = (_PyAttrCache *)(&ic[3 + k * 6] + 1);
        if (read_u32(attr_cache->version) != tp_ver) {
            return 0;
        }
        uint16_t strict_tag = attr_cache->index >> 13;
        PyObject *val_o = PyStackRef_AsPyObjectBorrow(args[k]);
        if (strict_tag != 0) {
            if ((strict_tag == 1 && (!PyLong_CheckExact(val_o) || PyBool_Check(val_o))) ||
                (strict_tag == 2 && !PyFloat_CheckExact(val_o)) ||
                (strict_tag == 3 && !PyUnicode_CheckExact(val_o)) ||
                (strict_tag == 4 && !PyBool_Check(val_o)) ||
                (strict_tag == 5 && val_o != Py_None && (!PyLong_CheckExact(val_o) || PyBool_Check(val_o))) ||
                (strict_tag == 6 && val_o != Py_None && !PyFloat_CheckExact(val_o)) ||
                (strict_tag == 7 && val_o != Py_None && !PyUnicode_CheckExact(val_o)))
            {
                return 0;
            }
        }
        if (param_tags != 0) {
            uint32_t ptag = param_tags & 0x7;
            if (ptag != 0 && _PyEval_StrictTagCheck(args[k], ptag)) {
                return 0;
            }
            param_tags >>= 3;
        }
    }
    return 1;
}

static inline Py_ALWAYS_INLINE int
_PyEval_IsArgsAliased(PyObject *loc_o, _PyStackRef *args, int oparg)
{
    for (int k = 0; k < oparg; k++) {
        if (PyStackRef_AsPyObjectBorrow(args[k]) == loc_o) {
            return 1;
        }
    }
    return 0;
}

static inline Py_ALWAYS_INLINE const _PyDataModelPlan *
_PyEval_CanFastDataModelInit(PyTypeObject *tp, PyFunctionObject *init_func,
                             _PyStackRef *args, int oparg)
{
    if (!_Py_datamodel_opt_enabled) {
        return NULL;
    }
    const _PyDataModelPlan *plan = _PyEval_GetOrCompileDataModelPlan(tp);
    if (plan == NULL || !plan->init_valid ||
        (PyObject *)init_func != plan->init_func ||
        init_func->func_version != plan->init_func_version ||
        init_func->func_defaults != plan->defaults_tuple ||
        oparg < plan->min_args || oparg > plan->n_fields)
    {
        return NULL;
    }
    PyCodeObject *co = (PyCodeObject *)init_func->func_code;
    uint32_t sig = _PyCode_GetStrictSig(co);
    uint32_t param_tags = (sig > 0x1F) ? (sig >> 8) : 0;
    if (param_tags != 0) {
        for (int k = 0; k < oparg; k++) {
            uint32_t ptag = param_tags & 0x7;
            if (ptag != 0 && _PyEval_StrictTagCheck(args[k], ptag)) {
                return NULL;
            }
            param_tags >>= 3;
        }
    }
    return plan;
}

static inline Py_ALWAYS_INLINE PyObject *
_PyEval_AllocOrReuseStruct(_PyInterpreterFrame *frame, _Py_CODEUNIT *next_instr,
                           PyTypeObject *tp, PyFunctionObject *init_func,
                           int oparg, int is_tracing)
{
    if (!is_tracing) {
        int is_return_alloc = 0;
        if (next_instr != NULL) {
            if (next_instr[0].op.code == STORE_FAST) {
                _PyStackRef *args = _PyFrame_GetStackPointer(frame) - oparg;
                int target_v = next_instr[0].op.arg;
                _PyStackRef loc_ref = frame->localsplus[target_v];
                if (!PyStackRef_IsNull(loc_ref) && PyStackRef_RefcountOnObject(loc_ref)) {
                    PyObject *loc_o = PyStackRef_AsPyObjectBorrow(loc_ref);
                    if (Py_TYPE(loc_o) == tp &&
                        _PyObject_IsUniquelyReferenced(loc_o) &&
                        (tp->tp_weaklistoffset == 0 ||
                         *((PyObject **)((char *)loc_o + tp->tp_weaklistoffset)) == NULL) &&
                        !_PyEval_IsArgsAliased(loc_o, args, oparg))
                    {
                        if (_PyEval_CanFastStructInit(tp, init_func, args, oparg)) {
                            frame->localsplus[target_v] = PyStackRef_None;
                            return PyStackRef_AsPyObjectSteal(loc_ref);
                        }
                        const _PyDataModelPlan *dm_plan = _PyEval_CanFastDataModelInit(tp, init_func, args, oparg);
                        if (dm_plan != NULL &&
                            (dm_plan->storage_kind == _PY_DATAMODEL_STORAGE_SLOT ||
                             (_PyObject_GetManagedDict(loc_o) == NULL &&
                              FT_ATOMIC_LOAD_UINT8(_PyObject_InlineValues(loc_o)->valid) &&
                              _PyObject_InlineValues(loc_o)->size == dm_plan->n_fields)))
                        {
                            frame->localsplus[target_v] = PyStackRef_None;
                            return PyStackRef_AsPyObjectSteal(loc_ref);
                        }
                    }
                }
            }
            else if (next_instr[0].op.code == RETURN_VALUE) {
                is_return_alloc = 1;
            }
        }
        else if (frame->owner != FRAME_OWNED_BY_INTERPRETER) {
            PyCodeObject *fco = _PyFrame_GetCode(frame);
            Py_ssize_t flen = Py_SIZE(fco);
            if (flen >= 5 &&
                _PyCode_CODE(fco)[flen - 1].op.code == RETURN_VALUE &&
                _PyCode_CODE(fco)[flen - 5].op.code == CALL_ALLOC_AND_ENTER_INIT)
            {
                is_return_alloc = 1;
            }
        }
        if (is_return_alloc) {
            _PyStackRef *args = _PyFrame_GetStackPointer(frame) - oparg;
            if (_PyEval_CanFastStructInit(tp, init_func, args, oparg)) {
                int nlocals = _PyFrame_GetCode(frame)->co_nlocalsplus;
                int limit = nlocals < 2 ? nlocals : 2;
                for (int idx = 0; idx < limit; idx++) {
                    _PyStackRef loc_ref = frame->localsplus[idx];
                    if (!PyStackRef_IsNull(loc_ref) && PyStackRef_RefcountOnObject(loc_ref)) {
                        PyObject *loc_o = PyStackRef_AsPyObjectBorrow(loc_ref);
                        if (Py_TYPE(loc_o) == tp &&
                            _PyObject_IsUniquelyReferenced(loc_o) &&
                            (tp->tp_weaklistoffset == 0 ||
                             *((PyObject **)((char *)loc_o + tp->tp_weaklistoffset)) == NULL) &&
                            !_PyEval_IsArgsAliased(loc_o, args, oparg))
                        {
                            int local_aliased = 0;
                            for (int j = 0; j < nlocals; j++) {
                                if (j != idx && !PyStackRef_IsNull(frame->localsplus[j]) &&
                                    PyStackRef_AsPyObjectBorrow(frame->localsplus[j]) == loc_o)
                                {
                                    local_aliased = 1;
                                    break;
                                }
                            }
                            if (!local_aliased) {
                                frame->localsplus[idx] = PyStackRef_None;
                                return PyStackRef_AsPyObjectSteal(loc_ref);
                            }
                        }
                    }
                }
                _PyInterpreterFrame *caller = frame->previous;
                if (caller != NULL &&
                    caller->owner != FRAME_OWNED_BY_INTERPRETER &&
                    caller->return_offset == (1 + INLINE_CACHE_ENTRIES_BINARY_OP) &&
                    caller->instr_ptr != NULL &&
                    caller->instr_ptr[0].op.code == BINARY_OP_SUBSCR_GETITEM &&
                    PyBytes_GET_SIZE(_PyFrame_GetCode(caller)->co_exceptiontable) == 0)
                {
                    _Py_CODEUNIT *caller_next = caller->instr_ptr + caller->return_offset;
                    int target_v = -1;
                    int forbid_v = -1;
                    if (caller_next[0].op.code == STORE_FAST) {
                        target_v = caller_next[0].op.arg;
                    }
                    else if ((caller_next[0].op.code == LOAD_FAST_BORROW ||
                              caller_next[0].op.code == LOAD_FAST) &&
                             caller_next[1].op.code == BINARY_OP_SUBSCR_GETITEM &&
                             caller_next[1 + (1 + INLINE_CACHE_ENTRIES_BINARY_OP)].op.code == STORE_FAST)
                    {
                        int f_v = caller_next[0].op.arg;
                        int t_v = caller_next[1 + (1 + INLINE_CACHE_ENTRIES_BINARY_OP)].op.arg;
                        int op2 = caller_next[1].op.arg;
                        if (t_v != f_v && (unsigned)op2 < _Py_SPEC_CACHE_BINOP_COUNT &&
                            !PyStackRef_IsNull(caller->localsplus[f_v]))
                        {
                            _PyTypeExtraSpecCache *xc = _PyType_LookupExtraSpecCacheFast(_PyInterpreterState_GET(), tp);
                            if (xc != NULL && FT_ATOMIC_LOAD_PTR_ACQUIRE(xc->binop[op2]) != NULL) {
                                uint8_t flags2 = FT_ATOMIC_LOAD_UINT8_RELAXED(
                                    xc->binop_rhs_flags[op2]);
                                PyTypeObject *rhs2_tp = Py_TYPE(
                                    PyStackRef_AsPyObjectBorrow(caller->localsplus[f_v]));
                                if ((rhs2_tp == tp && (flags2 & _Py_BINOP_RHS_FLAG_SAME_TYPE)) ||
                                    (rhs2_tp == &PyFloat_Type && (flags2 & _Py_BINOP_RHS_FLAG_FLOAT)) ||
                                    (rhs2_tp == &PyLong_Type && (flags2 & _Py_BINOP_RHS_FLAG_INT)))
                                {
                                    forbid_v = f_v;
                                    target_v = t_v;
                                }
                            }
                        }
                    }
                    if (target_v >= 0) {
                        _PyStackRef loc_ref = caller->localsplus[target_v];
                        if (!PyStackRef_IsNull(loc_ref) && PyStackRef_RefcountOnObject(loc_ref)) {
                            PyObject *loc_o = PyStackRef_AsPyObjectBorrow(loc_ref);
                            if (Py_TYPE(loc_o) == tp &&
                                (tp->tp_weaklistoffset == 0 ||
                                 *((PyObject **)((char *)loc_o + tp->tp_weaklistoffset)) == NULL) &&
                                (forbid_v < 0 ||
                                 PyStackRef_AsPyObjectBorrow(caller->localsplus[forbid_v]) != loc_o) &&
                                !_PyEval_IsArgsAliased(loc_o, args, oparg))
                            {
                                int extra_refs = 0;
                                for (int j = 0; j < limit; j++) {
                                    if (!PyStackRef_IsNull(frame->localsplus[j]) &&
                                        PyStackRef_RefcountOnObject(frame->localsplus[j]) &&
                                        PyStackRef_AsPyObjectBorrow(frame->localsplus[j]) == loc_o)
                                    {
                                        extra_refs++;
                                    }
                                }
                                int uniquely_owned = (extra_refs == 0)
                                    ? _PyObject_IsUniquelyReferenced(loc_o)
                                    : (
                                #ifdef Py_GIL_DISABLED
                                        _Py_IsOwnedByCurrentThread(loc_o) &&
                                #endif
                                        Py_REFCNT(loc_o) == (Py_ssize_t)(1 + extra_refs));
                                if (uniquely_owned) {
                                    caller->localsplus[target_v] = PyStackRef_None;
                                    return PyStackRef_AsPyObjectSteal(loc_ref);
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    return (tp->tp_dictoffset == 0 && (tp->tp_flags & Py_TPFLAGS_IMMUTABLETYPE))
        ? _PyType_AllocNoTrack(tp, 0)
        : PyType_GenericAlloc(tp, 0);
}

static inline Py_ALWAYS_INLINE int
_PyEval_TryFastStructInit(_PyStackRef init, _PyStackRef self,
                          _PyStackRef *args, int oparg, int is_tracing)
{
    PyObject *self_o = PyStackRef_AsPyObjectBorrow(self);
    PyTypeObject *tp = Py_TYPE(self_o);
    PyFunctionObject *init_func = (PyFunctionObject *)PyStackRef_AsPyObjectBorrow(init);
    if (is_tracing || !_PyEval_CanFastStructInit(tp, init_func, args, oparg)) {
        const _PyDataModelPlan *plan = _PyEval_CanFastDataModelInit(tp, init_func, args, oparg);
        if (plan == NULL || (is_tracing && !plan->is_dataclass && !plan->is_attrs)) {
            if (!is_tracing && _Py_dotnet11_opt_enabled && oparg >= 1 && oparg <= 6) {
                PyObject *raw_args[6];
                for (int k = 0; k < oparg; k++) {
                    raw_args[k] = PyStackRef_AsPyObjectBorrow(args[k]);
                }
                if (_PyEval_TryFastSuperInit(tp, (PyObject *)init_func, self_o, raw_args, oparg)) {
                    for (int k = 0; k < oparg; k++) {
                        PyStackRef_CLOSE(args[k]);
                    }
                    PyStackRef_CLOSE(init);
                    args[-2] = self;
                    return 1;
                }
            }
            return 0;
        }
        PyDictValues *vals = NULL;
        if (plan->storage_kind == _PY_DATAMODEL_STORAGE_INLINE) {
            if (_PyObject_GetManagedDict(self_o) != NULL) {
                return 0;
            }
            vals = _PyObject_InlineValues(self_o);
            if (!FT_ATOMIC_LOAD_UINT8(vals->valid)) {
                return 0;
            }
        }
        int n_fields = plan->n_fields;
        for (int k = 0; k < oparg; k++) {
            char *addr = (char *)self_o + plan->field_offsets[k];
            PyObject *old_value = *(PyObject **)addr;
            PyObject *val_o = PyStackRef_AsPyObjectBorrow(args[k]);
            if (old_value == val_o) {
                PyStackRef_CLOSE(args[k]);
            }
            else {
                *(PyObject **)addr = PyStackRef_AsPyObjectSteal(args[k]);
                if (old_value == NULL) {
                    if (vals != NULL) {
                        _PyDictValues_AddToInsertionOrder(vals, plan->field_inline_idx[k]);
                    }
                }
                else {
                    Py_DECREF(old_value);
                }
            }
            STAT_INC(STORE_ATTR, hit);
        }
        if (oparg < n_fields) {
            PyObject *defs = plan->defaults_tuple;
            int min_args = plan->min_args;
            for (int k = oparg; k < n_fields; k++) {
                char *addr = (char *)self_o + plan->field_offsets[k];
                PyObject *old_value = *(PyObject **)addr;
                PyObject *def_val = PyTuple_GET_ITEM(defs, k - min_args);
                if (old_value != def_val) {
                    *(PyObject **)addr = Py_NewRef(def_val);
                    if (old_value == NULL) {
                        if (vals != NULL) {
                            _PyDictValues_AddToInsertionOrder(vals, plan->field_inline_idx[k]);
                        }
                    }
                    else {
                        Py_DECREF(old_value);
                    }
                }
                STAT_INC(STORE_ATTR, hit);
            }
        }
        PyStackRef_CLOSE(init);
        args[-2] = self;
        return 1;
    }
    _Py_CODEUNIT *ic = _PyCode_CODE((PyCodeObject *)init_func->func_code);
    for (int k = 0; k < oparg; k++) {
        _PyAttrCache *attr_cache = (_PyAttrCache *)(&ic[3 + k * 6] + 1);
        uint16_t offset = attr_cache->index & 0x1FFF;
        char *addr = (char *)self_o + offset;
        PyObject *old_value = *(PyObject **)addr;
        PyObject *val_o = PyStackRef_AsPyObjectBorrow(args[k]);
        if (old_value == val_o) {
            if (PyFloat_CheckExact(val_o)) {
                PyStackRef_CLOSE_SPECIALIZED(args[k], _PyFloat_ExactDealloc_Fast);
            }
            else if (PyLong_CheckExact(val_o)) {
                PyStackRef_CLOSE_SPECIALIZED(args[k], _PyLong_ExactDealloc);
            }
            else {
                PyStackRef_CLOSE(args[k]);
            }
        }
        else {
            *(PyObject **)addr = PyStackRef_AsPyObjectSteal(args[k]);
            if (old_value != NULL) {
                if (PyFloat_CheckExact(old_value)) {
                    _Py_DECREF_SPECIALIZED(old_value, _PyFloat_ExactDealloc_Fast);
                }
                else if (PyLong_CheckExact(old_value)) {
                    _Py_DECREF_SPECIALIZED(old_value, _PyLong_ExactDealloc);
                }
                else {
                    Py_DECREF(old_value);
                }
            }
        }
        STAT_INC(STORE_ATTR, hit);
    }
    PyStackRef_CLOSE(init);
    args[-2] = self;
    return 1;
}

static _Py_thread_local PyFloatObject _Py_tier1_scratch_float = {
    PyObject_HEAD_INIT(&PyFloat_Type)
    .ob_fval = 0.0
};

static inline Py_ALWAYS_INLINE int
_PyEval_WriteStructFloatSlot(PyObject **addr, PyObject *slot_o, double dres)
{
    if (_PyObject_IsUniquelyReferenced(slot_o)) {
        ((PyFloatObject *)slot_o)->ob_fval = dres;
        return 1;
    }
    PyObject *new_f = _PyFloat_FromDouble_Fast(dres);
    if (__builtin_expect(new_f == NULL, 0)) {
        PyErr_Clear();
        return 0;
    }
    *addr = new_f;
    _Py_DECREF_SPECIALIZED(slot_o, _PyFloat_ExactDealloc_Fast);
    return 1;
}

static inline Py_ALWAYS_INLINE int
_PyEval_DecodeSimpleCallArgs(PyThreadState *tstate, _PyInterpreterFrame *frame,
                             _Py_CODEUNIT *ni, int max_args, uint8_t target_call_op,
                             PyObject **out_args, int *out_nargs, _Py_CODEUNIT **out_call_instr)
{
    int nargs = 0;
    int pos = 0;
    PyObject *consts = NULL;
    for (;;) {
        uint8_t op = ni[pos].op.code;
        int arg = ni[pos].op.arg;
        if ((op == target_call_op ||
             (target_call_op == CALL_PY_EXACT_ARGS && op == CALL_PY_GENERAL)) &&
            arg == nargs)
        {
            *out_nargs = nargs;
            *out_call_instr = &ni[pos];
            return 1;
        }
        if (nargs >= max_args) {
            return 0;
        }
        if (op == LOAD_FAST || op == LOAD_FAST_BORROW) {
            _PyStackRef ref = frame->localsplus[arg];
            if (PyStackRef_IsNull(ref)) {
                return 0;
            }
            out_args[nargs++] = PyStackRef_AsPyObjectBorrow(ref);
            pos++;
        }
        else if (op == LOAD_FAST_LOAD_FAST || op == LOAD_FAST_BORROW_LOAD_FAST_BORROW) {
            if (nargs + 2 > max_args) {
                return 0;
            }
            _PyStackRef r0 = frame->localsplus[arg >> 4];
            _PyStackRef r1 = frame->localsplus[arg & 15];
            if (PyStackRef_IsNull(r0) || PyStackRef_IsNull(r1)) {
                return 0;
            }
            out_args[nargs++] = PyStackRef_AsPyObjectBorrow(r0);
            out_args[nargs++] = PyStackRef_AsPyObjectBorrow(r1);
            pos++;
        }
        else if (op == LOAD_CONST) {
            if (consts == NULL) {
                consts = _PyFrame_GetCode(frame)->co_consts;
            }
            out_args[nargs++] = PyTuple_GET_ITEM(consts, arg);
            pos++;
        }
        else if (op == LOAD_SMALL_INT) {
            out_args[nargs++] = (PyObject *)&_PyLong_SMALL_INTS[_PY_NSMALLNEGINTS + arg];
            pos++;
        }
        else if (op == LOAD_COMMON_CONSTANT) {
            out_args[nargs++] = PyStackRef_AsPyObjectBorrow(tstate->interp->common_consts[arg]);
            pos++;
        }
        else if (op == LOAD_DEREF) {
            _PyStackRef cref = frame->localsplus[arg];
            if (PyStackRef_IsNull(cref)) {
                return 0;
            }
            PyObject *cell = PyStackRef_AsPyObjectBorrow(cref);
            if (!PyCell_Check(cell) || PyCell_GET(cell) == NULL) {
                return 0;
            }
            out_args[nargs++] = PyCell_GET(cell);
            pos++;
        }
        else {
            return 0;
        }
    }
}

static inline Py_ALWAYS_INLINE int
_PyEval_TryFuseMethodWithValuesTier1(PyThreadState *tstate, _PyInterpreterFrame *frame,
                                     _Py_CODEUNIT **pnext_instr, PyObject *descr,
                                     _PyStackRef owner, int is_tracing,
                                     _PyStackRef *res_out)
{
    if (is_tracing || tstate->c_tracefunc || tstate->c_profilefunc ||
        IS_PEP523_HOOKED(tstate) || !PyFunction_Check(descr))
    {
        return 0;
    }
    PyObject *raw_args[4];
    int nargs = 0;
    _Py_CODEUNIT *call_instr = NULL;
    if (!_PyEval_DecodeSimpleCallArgs(tstate, frame, *pnext_instr, 3,
                                      CALL_PY_EXACT_ARGS, &raw_args[1], &nargs, &call_instr))
    {
        return 0;
    }
    uint32_t cached_fver = read_u32(((_PyCallCache *)(call_instr + 1))->func_version);
    if (cached_fver == 0 || ((PyFunctionObject *)descr)->func_version != cached_fver) {
        return 0;
    }
    raw_args[0] = PyStackRef_AsPyObjectBorrow(owner);
    if (_Py_dotnet11_opt_enabled &&
        (((PyCodeObject *)((PyFunctionObject *)descr)->func_code)->co_flags & CO_COROUTINE))
    {
        _Py_CODEUNIT *after_call = call_instr + 1 + INLINE_CACHE_ENTRIES_CALL;
        _Py_CODEUNIT *end_send_next = NULL;
        int async_handled = 0;
        PyObject *async_res = _PyEval_TryFastRuntimeAsyncAwait(
            tstate, frame, descr, raw_args, nargs + 1, after_call, &end_send_next, &async_handled);
        if (async_handled) {
            if (async_res == NULL) {
                return 0;
            }
            STAT_INC(LOAD_ATTR, hit);
            STAT_INC(CALL, hit);
            PyStackRef_CLOSE(owner);
            if (end_send_next->op.code == POP_TOP) {
                Py_DECREF(async_res);
                *pnext_instr = end_send_next + 1;
                return 2;
            }
            *res_out = PyStackRef_FromPyObjectSteal(async_res);
            *pnext_instr = end_send_next;
            return 1;
        }
        return 0;
    }
    int sf_handled = 0;
    PyObject *sf_res = _PyEval_TryFastStdlibFuncCall(
        tstate, descr, raw_args, nargs + 1, &sf_handled);
    if (!sf_handled || sf_res == NULL) {
        return 0;
    }
    STAT_INC(LOAD_ATTR, hit);
    STAT_INC(CALL, hit);
    PyStackRef_CLOSE(owner);
    _Py_CODEUNIT *after_call = call_instr + 1 + INLINE_CACHE_ENTRIES_CALL;
    if (after_call->op.code == POP_TOP) {
        Py_DECREF(sf_res);
        *pnext_instr = after_call + 1;
        return 2;
    }
    *res_out = PyStackRef_FromPyObjectSteal(sf_res);
    *pnext_instr = after_call;
    return 1;
}

static inline Py_ALWAYS_INLINE int
_PyEval_TryFuseMethodNoDictTier1(PyThreadState *tstate, _PyInterpreterFrame *frame,
                                 _Py_CODEUNIT **pnext_instr, PyObject *descr,
                                 _PyStackRef owner, int is_tracing,
                                 _PyStackRef *res_out)
{
    if (is_tracing || tstate->c_tracefunc || tstate->c_profilefunc ||
        !Py_IS_TYPE(descr, &PyMethodDescr_Type))
    {
        return 0;
    }
    PyObject *owner_o = PyStackRef_AsPyObjectBorrow(owner);
    int is_dict = PyDict_CheckExact(owner_o);
    if (!is_dict && !PyUnicode_CheckExact(owner_o)) {
        return 0;
    }
    PyObject *fast_args[2];
    int nargs = 0;
    _Py_CODEUNIT *call_instr = NULL;
    if (!_PyEval_DecodeSimpleCallArgs(tstate, frame, *pnext_instr, 2,
                                      CALL_METHOD_DESCRIPTOR_FAST, fast_args, &nargs, &call_instr))
    {
        return 0;
    }
    if (nargs < 1 || nargs > 2) {
        return 0;
    }
    if (is_dict && !PyUnicode_CheckExact(fast_args[0]) && !PyLong_CheckExact(fast_args[0])) {
        return 0;
    }
    PyMethodDescrObject *method = (PyMethodDescrObject *)descr;
    if ((method->d_method->ml_flags & _Py_METH_CALL_FLAGS) != METH_FASTCALL) {
        return 0;
    }
    int md_handled = 0;
    PyObject *res_o = _PyEval_TryFastMethodDescriptorFast(
        (void *)method->d_method->ml_meth, owner_o, fast_args, nargs, &md_handled);
    if (!md_handled || res_o == NULL) {
        if (_PyErr_Occurred(tstate)) {
            _PyErr_Clear(tstate);
        }
        return 0;
    }
    STAT_INC(LOAD_ATTR, hit);
    STAT_INC(CALL, hit);
    PyStackRef_CLOSE(owner);
    _Py_CODEUNIT *after_call = call_instr + 1 + INLINE_CACHE_ENTRIES_CALL;
    if (after_call->op.code == POP_TOP) {
        Py_DECREF(res_o);
        *pnext_instr = after_call + 1;
        return 2;
    }
    if (after_call->op.code == TO_BOOL_BOOL && PyBool_Check(res_o)) {
        after_call += 1 + INLINE_CACHE_ENTRIES_TO_BOOL;
    }
    *res_out = PyStackRef_FromPyObjectSteal(res_o);
    *pnext_instr = after_call;
    return 1;
}

static inline Py_ALWAYS_INLINE int
_PyEval_TryFastStdlibPyExactArgs(PyThreadState *tstate, _PyInterpreterFrame *frame,
                                 _PyStackRef *stack_pointer, _PyStackRef callable,
                                 _PyStackRef self_or_null, _PyStackRef *args, int oparg,
                                 _Py_CODEUNIT **pnext_instr, int *out_err)
{
    *out_err = 0;
    if ((!_Py_stdlib_meta_opt_enabled && !_Py_dotnet11_opt_enabled) ||
        tstate->interp->jit ||
        tstate->c_tracefunc || tstate->c_profilefunc)
    {
        return 0;
    }
    int has_self = !PyStackRef_IsNull(self_or_null);
    int total_args = oparg + has_self;
    if (total_args < 1 || total_args > 5) {
        return 0;
    }
    PyObject *raw_args[5];
    if (has_self) {
        raw_args[0] = PyStackRef_AsPyObjectBorrow(self_or_null);
        for (int i = 0; i < oparg; i++) {
            raw_args[i + 1] = PyStackRef_AsPyObjectBorrow(args[i]);
        }
    }
    else {
        for (int i = 0; i < oparg; i++) {
            raw_args[i] = PyStackRef_AsPyObjectBorrow(args[i]);
        }
    }
    PyObject *func_o = PyStackRef_AsPyObjectBorrow(callable);
    int sf_handled = 0;
    PyObject *sf_res = NULL;
    _Py_CODEUNIT *end_send_next = NULL;
    _PyFrame_SetStackPointer(frame, stack_pointer);
    _PyFrame_StackPointerValidate(frame);
    if (_Py_dotnet11_opt_enabled &&
        (((PyCodeObject *)((PyFunctionObject *)func_o)->func_code)->co_flags & CO_COROUTINE))
    {
        if (pnext_instr != NULL) {
            sf_res = _PyEval_TryFastRuntimeAsyncAwait(
                tstate, frame, func_o, raw_args, total_args, *pnext_instr, &end_send_next, &sf_handled);
        }
    }
    else {
        sf_res = _PyEval_TryFastStdlibFuncCall(
            tstate, func_o, raw_args, total_args, &sf_handled);
    }
    if (sf_handled) {
        _PyFrame_SetStackPointer(frame, stack_pointer - 2 - oparg);
        for (int i = 0; i < oparg; i++) {
            PyStackRef_CLOSE(args[i]);
        }
        if (has_self) {
            PyStackRef_CLOSE(self_or_null);
        }
        PyStackRef_CLOSE(callable);
        _PyFrame_SetStackPointer(frame, stack_pointer);
        _PyFrame_StackPointerInvalidate(frame);
        if (sf_res == NULL) {
            *out_err = 1;
            return 1;
        }
        if (end_send_next != NULL && pnext_instr != NULL) {
            *pnext_instr = end_send_next;
        }
        args[-2] = PyStackRef_FromPyObjectSteal(sf_res);
        return 1;
    }
    _PyFrame_StackPointerInvalidate(frame);
    return 0;
}

static inline PyObject *
_PyEval_TryFastCallKwNonPy(PyThreadState *tstate, _PyStackRef callable,
                           _PyStackRef self_or_null, _PyStackRef *arguments,
                           int total_args, _PyStackRef kwnames, int *out_fast_done)
{
    *out_fast_done = 0;
    PyObject *res_o = NULL;
    PyObject *callable_o = PyStackRef_AsPyObjectBorrow(callable);
    PyObject *kwnames_o = PyStackRef_AsPyObjectBorrow(kwnames);
    if ((_Py_datamodel_opt_enabled || _Py_pyparsing_opt_enabled) &&
        PyStackRef_IsNull(self_or_null) &&
        total_args <= _PY_DATAMODEL_MAX_FIELDS + 1)
    {
        if (PyType_Check(callable_o)) {
            PyObject *raw_args[_PY_DATAMODEL_MAX_FIELDS + 1];
            for (int i = 0; i < total_args; i++) {
                raw_args[i] = PyStackRef_AsPyObjectBorrow(arguments[i]);
            }
            res_o = _PyEval_TryFastTypeKwCall(
                (PyTypeObject *)callable_o, raw_args, total_args, kwnames_o);
            if (res_o != NULL || _PyErr_Occurred(tstate)) {
                for (int i = 0; i < total_args; i++) {
                    PyStackRef_CLOSE(arguments[i]);
                }
                PyStackRef_CLOSE(kwnames);
                PyStackRef_CLOSE(callable);
                *out_fast_done = 1;
                return res_o;
            }
        }
        else if (_Py_datamodel_opt_enabled && PyFunction_Check(callable_o)) {
            PyObject *raw_args[_PY_DATAMODEL_MAX_FIELDS + 1];
            for (int i = 0; i < total_args; i++) {
                raw_args[i] = PyStackRef_AsPyObjectBorrow(arguments[i]);
            }
            int dm_handled = 0;
            res_o = _PyEval_TryFastDataModelKwCall(
                callable_o, raw_args, total_args, kwnames_o, &dm_handled);
            if (dm_handled) {
                for (int i = 0; i < total_args; i++) {
                    PyStackRef_CLOSE(arguments[i]);
                }
                PyStackRef_CLOSE(kwnames);
                PyStackRef_CLOSE(callable);
                *out_fast_done = 1;
                return res_o;
            }
        }
    }
    if (_Py_pyparsing_opt_enabled && total_args >= 2 && total_args <= 6 &&
        PyFunction_Check(callable_o))
    {
        PyObject *raw_args[6];
        for (int i = 0; i < total_args; i++) {
            raw_args[i] = PyStackRef_AsPyObjectBorrow(arguments[i]);
        }
        int pp_handled = 0;
        res_o = _PyEval_TryFastPyparsingKwCall(
            callable_o, raw_args, total_args, kwnames_o, &pp_handled);
        if (pp_handled) {
            for (int i = 0; i < total_args; i++) {
                PyStackRef_CLOSE(arguments[i]);
            }
            PyStackRef_CLOSE(kwnames);
            PyStackRef_CLOSE(callable);
            *out_fast_done = 1;
            return res_o;
        }
    }
    if (_Py_tree_opt_enabled && total_args >= 1 && total_args <= 10 &&
        PyFunction_Check(callable_o))
    {
        PyObject *raw_args[10];
        for (int i = 0; i < total_args; i++) {
            raw_args[i] = PyStackRef_AsPyObjectBorrow(arguments[i]);
        }
        int tr_handled = 0;
        res_o = _PyEval_TryFastTreeKwCall(
            callable_o, raw_args, total_args, kwnames_o, &tr_handled);
        if (tr_handled) {
            for (int i = 0; i < total_args; i++) {
                PyStackRef_CLOSE(arguments[i]);
            }
            PyStackRef_CLOSE(kwnames);
            PyStackRef_CLOSE(callable);
            *out_fast_done = 1;
            return res_o;
        }
    }
    return NULL;
}

static inline Py_ALWAYS_INLINE int
_PyEval_LoadAttrSlotTier1(_PyInterpreterFrame *frame, _Py_CODEUNIT **pnext_instr,
                          PyObject *owner_o, uint16_t index, int oparg,
                          int is_tracing, _PyStackRef *attr_out)
{
    if (__builtin_expect((index >> 13) == 2 && !(oparg & 1) && !is_tracing, 0)) {
        _Py_CODEUNIT *ni = *pnext_instr;
        uint32_t tp_ver = Py_TYPE(owner_o)->tp_version_tag;
        for (;;) {
            PyObject **addr = (PyObject **)((char *)owner_o + (index & 0x1FFF));
            PyObject *attr_o = FT_ATOMIC_LOAD_PTR_ACQUIRE(*addr);
            if (__builtin_expect(attr_o == NULL || !PyFloat_CheckExact(attr_o), 0)) {
                return 0;
            }
            double lhs_fval = ((PyFloatObject *)attr_o)->ob_fval;
            uint8_t op0 = ni[0].op.code;
            if (op0 == LOAD_FAST_BORROW || op0 == LOAD_CONST) {
                uint8_t op1 = ni[1].op.code;
                if (op1 == BINARY_OP_ADD_FLOAT ||
                    op1 == BINARY_OP_SUBTRACT_FLOAT ||
                    op1 == BINARY_OP_MULTIPLY_FLOAT)
                {
                    PyObject *rhs_o = (op0 == LOAD_FAST_BORROW)
                        ? PyStackRef_AsPyObjectBorrow(frame->localsplus[ni[0].op.arg])
                        : PyTuple_GET_ITEM(_PyFrame_GetCode(frame)->co_consts, ni[0].op.arg);
                    if (PyFloat_CheckExact(rhs_o)) {
                        if (ni[7].op.code == LOAD_FAST_BORROW &&
                            PyStackRef_AsPyObjectBorrow(frame->localsplus[ni[7].op.arg]) == owner_o &&
                            ni[8].op.code == STORE_ATTR_SLOT &&
                            read_u16(&ni[12].cache) == index)
                        {
                            double rhs_fval = ((PyFloatObject *)rhs_o)->ob_fval;
                            double dres = (op1 == BINARY_OP_ADD_FLOAT) ? (lhs_fval + rhs_fval)
                                        : (op1 == BINARY_OP_SUBTRACT_FLOAT ? (lhs_fval - rhs_fval)
                                                                           : (lhs_fval * rhs_fval));
                            if (!_PyEval_WriteStructFloatSlot(addr, attr_o, dres)) {
                                return 0;
                            }
                            if (ni[13].op.code == LOAD_FAST_BORROW &&
                                ni[13].op.arg == ni[7].op.arg &&
                                ni[14].op.code == LOAD_ATTR_SLOT &&
                                !(ni[14].op.arg & 1) &&
                                read_u32(&ni[16].cache) == tp_ver)
                            {
                                uint16_t next_idx = read_u16(&ni[18].cache);
                                if ((next_idx >> 13) == 2 &&
                                    *(PyObject **)((char *)owner_o + (next_idx & 0x1FFF)) != NULL)
                                {
                                    index = next_idx;
                                    ni += 24;
                                    continue;
                                }
                            }
                            *pnext_instr = ni + 7;
                            *attr_out = PyStackRef_FromPyObjectBorrow(*addr);
                            return 1;
                        }
                        if (op1 == BINARY_OP_MULTIPLY_FLOAT &&
                            ni[7].op.code == LOAD_CONST &&
                            (ni[8].op.code == BINARY_OP_ADD_FLOAT ||
                             ni[8].op.code == BINARY_OP_SUBTRACT_FLOAT) &&
                            ni[14].op.code == LOAD_FAST_BORROW &&
                            PyStackRef_AsPyObjectBorrow(frame->localsplus[ni[14].op.arg]) == owner_o &&
                            ni[15].op.code == STORE_ATTR_SLOT &&
                            read_u16(&ni[19].cache) == index)
                        {
                            PyObject *c2_o = PyTuple_GET_ITEM(
                                _PyFrame_GetCode(frame)->co_consts, ni[7].op.arg);
                            if (PyFloat_CheckExact(c2_o)) {
                                double t1 = lhs_fval * ((PyFloatObject *)rhs_o)->ob_fval;
                                double c2 = ((PyFloatObject *)c2_o)->ob_fval;
                                double dres = (ni[8].op.code == BINARY_OP_ADD_FLOAT) ? (t1 + c2) : (t1 - c2);
                                if (!_PyEval_WriteStructFloatSlot(addr, attr_o, dres)) {
                                    return 0;
                                }
                                if (ni[20].op.code == LOAD_FAST_BORROW &&
                                    ni[20].op.arg == ni[14].op.arg &&
                                    ni[21].op.code == LOAD_ATTR_SLOT &&
                                    !(ni[21].op.arg & 1) &&
                                    read_u32(&ni[23].cache) == tp_ver)
                                {
                                    uint16_t next_idx = read_u16(&ni[25].cache);
                                    if ((next_idx >> 13) == 2 &&
                                        *(PyObject **)((char *)owner_o + (next_idx & 0x1FFF)) != NULL)
                                    {
                                        index = next_idx;
                                        ni += 31;
                                        continue;
                                    }
                                }
                                *pnext_instr = ni + 14;
                                *attr_out = PyStackRef_FromPyObjectBorrow(*addr);
                                return 1;
                            }
                        }
                    }
                }
                if (op0 == LOAD_FAST_BORROW &&
                    PyStackRef_AsPyObjectBorrow(frame->localsplus[ni[0].op.arg]) == owner_o &&
                    op1 == LOAD_ATTR_SLOT &&
                    !(ni[1].op.arg & 1) &&
                    read_u32(&ni[3].cache) == tp_ver)
                {
                    uint16_t idx2 = read_u16(&ni[5].cache);
                    if ((idx2 >> 13) == 2) {
                        PyObject *s2_o = *(PyObject **)((char *)owner_o + (idx2 & 0x1FFF));
                        if (s2_o != NULL && PyFloat_CheckExact(s2_o)) {
                            double s2_fval = ((PyFloatObject *)s2_o)->ob_fval;
                            uint8_t op11 = ni[11].op.code;
                            if (op11 == LOAD_FAST_BORROW &&
                                ni[12].op.code == BINARY_OP_MULTIPLY_FLOAT &&
                                (ni[18].op.code == BINARY_OP_ADD_FLOAT ||
                                 ni[18].op.code == BINARY_OP_SUBTRACT_FLOAT) &&
                                ni[24].op.code == LOAD_FAST_BORROW &&
                                ni[24].op.arg == ni[0].op.arg &&
                                ni[25].op.code == STORE_ATTR_SLOT &&
                                read_u16(&ni[29].cache) == index)
                            {
                                PyObject *dt_o = PyStackRef_AsPyObjectBorrow(
                                    frame->localsplus[ni[11].op.arg]);
                                if (PyFloat_CheckExact(dt_o)) {
                                    double prod = s2_fval * ((PyFloatObject *)dt_o)->ob_fval;
                                    double dres = (ni[18].op.code == BINARY_OP_ADD_FLOAT)
                                                  ? (lhs_fval + prod) : (lhs_fval - prod);
                                    if (!_PyEval_WriteStructFloatSlot(addr, attr_o, dres)) {
                                        return 0;
                                    }
                                    if (ni[30].op.code == LOAD_FAST_BORROW &&
                                        ni[30].op.arg == ni[0].op.arg &&
                                        ni[31].op.code == LOAD_ATTR_SLOT &&
                                        !(ni[31].op.arg & 1) &&
                                        read_u32(&ni[33].cache) == tp_ver)
                                    {
                                        uint16_t next_idx = read_u16(&ni[35].cache);
                                        if ((next_idx >> 13) == 2 &&
                                            *(PyObject **)((char *)owner_o + (next_idx & 0x1FFF)) != NULL)
                                        {
                                            index = next_idx;
                                            ni += 41;
                                            continue;
                                        }
                                    }
                                    *pnext_instr = ni + 24;
                                    *attr_out = PyStackRef_FromPyObjectBorrow(*addr);
                                    return 1;
                                }
                            }
                            else if ((op11 == BINARY_OP_ADD_FLOAT || op11 == BINARY_OP_SUBTRACT_FLOAT) &&
                                     ni[17].op.code == LOAD_FAST_BORROW &&
                                     ni[17].op.arg == ni[0].op.arg &&
                                     ni[18].op.code == LOAD_ATTR_SLOT &&
                                     !(ni[18].op.arg & 1) &&
                                     read_u32(&ni[20].cache) == tp_ver)
                            {
                                uint16_t idx3 = read_u16(&ni[22].cache);
                                uint8_t op28 = ni[28].op.code;
                                if ((idx3 >> 13) == 2 &&
                                    (op28 == BINARY_OP_ADD_FLOAT || op28 == BINARY_OP_SUBTRACT_FLOAT))
                                {
                                    PyObject *s3_o = *(PyObject **)((char *)owner_o + (idx3 & 0x1FFF));
                                    if (s3_o != NULL && PyFloat_CheckExact(s3_o)) {
                                        double t1 = (op11 == BINARY_OP_ADD_FLOAT)
                                                    ? (lhs_fval + s2_fval) : (lhs_fval - s2_fval);
                                        double s3_fval = ((PyFloatObject *)s3_o)->ob_fval;
                                        double dres = (op28 == BINARY_OP_ADD_FLOAT)
                                                      ? (t1 + s3_fval) : (t1 - s3_fval);
                                        if (ni[34].op.code == RETURN_VALUE) {
                                            PyObject *res_f = _PyFloat_FromDouble_Fast(dres);
                                            if (__builtin_expect(res_f == NULL, 0)) {
                                                PyErr_Clear();
                                                return 0;
                                            }
                                            *pnext_instr = ni + 34;
                                            *attr_out = PyStackRef_FromPyObjectStealMortal(res_f);
                                            return 1;
                                        }
                                        if (ni[34].op.code == LOAD_FAST_BORROW &&
                                            ni[34].op.arg == ni[0].op.arg &&
                                            ni[35].op.code == STORE_ATTR_SLOT &&
                                            read_u16(&ni[39].cache) == index)
                                        {
                                            if (!_PyEval_WriteStructFloatSlot(addr, attr_o, dres)) {
                                                return 0;
                                            }
                                            *pnext_instr = ni + 34;
                                            *attr_out = PyStackRef_FromPyObjectBorrow(*addr);
                                            return 1;
                                        }
                                    }
                                }
                            }
                            else if (idx2 == index &&
                                     op11 == BINARY_OP_MULTIPLY_FLOAT &&
                                     ni[17].op.code == LOAD_FAST_BORROW &&
                                     ni[17].op.arg == ni[0].op.arg &&
                                     ni[18].op.code == LOAD_ATTR_SLOT &&
                                     ni[28].op.code == LOAD_FAST_BORROW &&
                                     ni[28].op.arg == ni[0].op.arg &&
                                     ni[29].op.code == LOAD_ATTR_SLOT &&
                                     ni[39].op.code == BINARY_OP_MULTIPLY_FLOAT &&
                                     ni[45].op.code == BINARY_OP_ADD_FLOAT &&
                                     ni[51].op.code == LOAD_FAST_BORROW &&
                                     ni[51].op.arg == ni[0].op.arg &&
                                     ni[52].op.code == LOAD_ATTR_SLOT &&
                                     ni[62].op.code == LOAD_FAST_BORROW &&
                                     ni[62].op.arg == ni[0].op.arg &&
                                     ni[63].op.code == LOAD_ATTR_SLOT &&
                                     ni[73].op.code == BINARY_OP_MULTIPLY_FLOAT &&
                                     ni[79].op.code == BINARY_OP_ADD_FLOAT &&
                                     ni[85].op.code == LOAD_FAST_BORROW &&
                                     ni[85].op.arg == ni[0].op.arg &&
                                     ni[86].op.code == LOAD_ATTR_SLOT &&
                                     ni[96].op.code == BINARY_OP_MULTIPLY_FLOAT &&
                                     ni[102].op.code == RETURN_VALUE)
                            {
                                uint16_t idx_y = read_u16(&ni[22].cache);
                                uint16_t idx_z = read_u16(&ni[56].cache);
                                uint16_t idx_m = read_u16(&ni[90].cache);
                                if (read_u16(&ni[33].cache) == idx_y &&
                                    read_u16(&ni[67].cache) == idx_z &&
                                    (idx_y >> 13) == 2 && (idx_z >> 13) == 2 && (idx_m >> 13) == 2 &&
                                    read_u32(&ni[20].cache) == tp_ver &&
                                    read_u32(&ni[31].cache) == tp_ver &&
                                    read_u32(&ni[54].cache) == tp_ver &&
                                    read_u32(&ni[65].cache) == tp_ver &&
                                    read_u32(&ni[88].cache) == tp_ver)
                                {
                                    PyObject *y_o = *(PyObject **)((char *)owner_o + (idx_y & 0x1FFF));
                                    PyObject *z_o = *(PyObject **)((char *)owner_o + (idx_z & 0x1FFF));
                                    PyObject *m_o = *(PyObject **)((char *)owner_o + (idx_m & 0x1FFF));
                                    if (y_o != NULL && z_o != NULL && m_o != NULL &&
                                        PyFloat_CheckExact(y_o) &&
                                        PyFloat_CheckExact(z_o) &&
                                        PyFloat_CheckExact(m_o))
                                    {
                                        double yv = ((PyFloatObject *)y_o)->ob_fval;
                                        double zv = ((PyFloatObject *)z_o)->ob_fval;
                                        double mv = ((PyFloatObject *)m_o)->ob_fval;
                                        double dres = (lhs_fval * lhs_fval + yv * yv + zv * zv) * mv;
                                        PyObject *res_f = _PyFloat_FromDouble_Fast(dres);
                                        if (__builtin_expect(res_f == NULL, 0)) {
                                            PyErr_Clear();
                                            return 0;
                                        }
                                        *pnext_instr = ni + 102;
                                        *attr_out = PyStackRef_FromPyObjectStealMortal(res_f);
                                        return 1;
                                    }
                                }
                            }
                        }
                    }
                }
            }
            break;
        }
        *pnext_instr = ni;
    }
    return _PyEval_LoadAttrSlotFast(owner_o, index, oparg, attr_out);
}

static inline Py_ALWAYS_INLINE int
_PyEval_Tier1FloatInPlace(_PyInterpreterFrame *frame, _Py_CODEUNIT *next_instr,
                          _PyStackRef *stack_pointer,
                          _PyStackRef left, _PyStackRef right,
                          PyObject *left_o, PyObject *right_o,
                          double dres, _PyStackRef *res_out,
                          _PyStackRef *l_out, _PyStackRef *r_out)
{
    if (PyStackRef_RefcountOnObject(left) &&
        _PyObject_IsUniquelyReferenced(left_o))
    {
        ((PyFloatObject *)left_o)->ob_fval = dres;
        *res_out = left;
        *l_out = PyStackRef_FromPyObjectBorrow(left_o);
        *r_out = right;
        return 1;
    }
    if (PyStackRef_RefcountOnObject(right) &&
        _PyObject_IsUniquelyReferenced(right_o))
    {
        ((PyFloatObject *)right_o)->ob_fval = dres;
        *res_out = right;
        *l_out = left;
        *r_out = PyStackRef_FromPyObjectBorrow(right_o);
        return 1;
    }
    if (!PyStackRef_RefcountOnObject(left) &&
        _PyCode_GetStrictSig(_PyFrame_GetCode(frame)) != 0)
    {
        uint8_t next_op = next_instr[0].op.code;
        if (next_op == STORE_FAST) {
            int target_v = next_instr[0].op.arg;
            _PyStackRef loc_ref = frame->localsplus[target_v];
            if (PyStackRef_RefcountOnObject(loc_ref)) {
                PyObject *loc_o = PyStackRef_AsPyObjectBorrow(loc_ref);
                if (PyFloat_CheckExact(loc_o) && _PyObject_IsUniquelyReferenced(loc_o)) {
                    ((PyFloatObject *)loc_o)->ob_fval = dres;
                    frame->localsplus[target_v] = PyStackRef_None;
                    *res_out = loc_ref;
                    *l_out = left;
                    *r_out = right;
                    return 1;
                }
            }
        }
        else if (next_op == LOAD_FAST_BORROW &&
                 right_o != left_o &&
                 _PyObject_IsUniquelyReferenced(left_o))
        {
            uint8_t op1 = next_instr[1].op.code;
            if ((op1 == BINARY_OP_SUBTRACT_FLOAT || op1 == BINARY_OP_ADD_FLOAT) &&
                next_instr[7].op.code == STORE_FAST &&
                next_instr[0].op.arg != next_instr[7].op.arg)
            {
                int target_v = next_instr[7].op.arg;
                _PyStackRef loc_ref = frame->localsplus[target_v];
                if (PyStackRef_RefcountOnObject(loc_ref) &&
                    PyStackRef_AsPyObjectBorrow(loc_ref) == left_o)
                {
                    ((PyFloatObject *)left_o)->ob_fval = dres;
                    frame->localsplus[target_v] = PyStackRef_None;
                    *res_out = loc_ref;
                    *l_out = left;
                    *r_out = right;
                    return 1;
                }
            }
            else if (op1 == LOAD_ATTR_SLOT &&
                     (next_instr[11].op.code == BINARY_OP_ADD_FLOAT ||
                      next_instr[11].op.code == BINARY_OP_SUBTRACT_FLOAT) &&
                     next_instr[17].op.code == STORE_FAST &&
                     next_instr[0].op.arg != next_instr[17].op.arg)
            {
                int target_v = next_instr[17].op.arg;
                _PyStackRef loc_ref = frame->localsplus[target_v];
                if (PyStackRef_RefcountOnObject(loc_ref) &&
                    PyStackRef_AsPyObjectBorrow(loc_ref) == left_o)
                {
                    ((PyFloatObject *)left_o)->ob_fval = dres;
                    frame->localsplus[target_v] = PyStackRef_None;
                    *res_out = loc_ref;
                    *l_out = left;
                    *r_out = right;
                    return 1;
                }
            }
        }
        else if (!PyStackRef_RefcountOnObject(right) &&
                 (next_op == BINARY_OP_ADD_FLOAT ||
                  next_op == BINARY_OP_SUBTRACT_FLOAT ||
                  next_op == BINARY_OP_MULTIPLY_FLOAT))
        {
            PyObject *nos_o = PyStackRef_AsPyObjectBorrow(stack_pointer[-3]);
            if (PyFloat_CheckExact(nos_o)) {
                _Py_tier1_scratch_float.ob_fval = dres;
                *res_out = PyStackRef_FromPyObjectBorrow((PyObject *)&_Py_tier1_scratch_float);
                *l_out = left;
                *r_out = right;
                return 1;
            }
        }
    }
    return 0;
}

static inline void
_PyEval_FormatStrictParamError(PyThreadState *tstate, _PyInterpreterFrame *frame, uint32_t sig)
{
    PyCodeObject *co = _PyFrame_GetCode(frame);
    uint32_t param_tags = sig >> 5;
    _PyStackRef *locals = frame->localsplus;
    int i = 0;
    while (param_tags != 0) {
        uint32_t tag = param_tags & 0x7;
        if (tag != 0 && _PyEval_StrictTagCheck(locals[i], tag)) {
            PyObject *val = PyStackRef_AsPyObjectBorrow(locals[i]);
            PyObject *pname = PyTuple_GET_ITEM(co->co_localsplusnames, i);
            _PyErr_Format(tstate, PyExc_TypeError,
                          "@strict type violation in %U(): argument '%U' expected %s, got %s (%R)",
                          co->co_qualname, pname, _PyEval_StrictTagName(tag),
                          Py_TYPE(val)->tp_name, val);
            return;
        }
        param_tags >>= 3;
        i++;
    }
}

static inline Py_ALWAYS_INLINE int
_PyEval_StrictParamsErrCheck(PyThreadState *tstate, _PyInterpreterFrame *frame)
{
    uint32_t sig = _PyCode_GetStrictSig(_PyFrame_GetCode(frame));
    if (sig > 0x1F) {
        if (__builtin_expect(_PyEval_StrictParamsCheck(frame), 0)) {
            tstate->current_frame = frame;
            _PyEval_FormatStrictParamError(tstate, frame, sig);
            return 1;
        }
    }
    return 0;
}

static inline Py_ALWAYS_INLINE int
_PyEval_StrictReturnCheck(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyStackRef retval)
{
    uint32_t sig = _PyCode_GetStrictSig(_PyFrame_GetCode(frame));
    if ((sig & 0x1C) != 0) {
        uint32_t tag = (sig >> 2) & 0x7;
        if (__builtin_expect(_PyEval_StrictTagCheck(retval, tag), 0)) {
            tstate->current_frame = frame;
            PyCodeObject *co = _PyFrame_GetCode(frame);
            PyObject *val = PyStackRef_AsPyObjectBorrow(retval);
            _PyErr_Format(tstate, PyExc_TypeError,
                          "@strict type violation in %U(): return value expected %s, got %s (%R)",
                          co->co_qualname, _PyEval_StrictTagName(tag),
                          Py_TYPE(val)->tp_name, val);
            return 1;
        }
    }
    return 0;
}

#ifndef Py_GIL_DISABLED
static struct {
    PyObject_VAR_HEAD
    Py_hash_t ob_hash;
    PyObject *ob_item[2];
} _Py_scratch_tuple2 = {
    .ob_base = _PyVarObject_HEAD_INIT(&PyTuple_Type, 2),
    .ob_hash = -1,
    .ob_item = {NULL, NULL},
};
#endif

typedef struct {
    char typecode[3];
    int itemsize;
} _PyEvalArrayDescrPrefix;

typedef struct {
    PyObject_VAR_HEAD
    char *ob_item;
    Py_ssize_t allocated;
    const _PyEvalArrayDescrPrefix *ob_descr;
    PyObject *weakreflist;
    Py_ssize_t ob_exports;
} _PyEvalArrayObjectLayout;

static inline Py_ALWAYS_INLINE int
_PyEval_StoreSubscrFast(PyObject *container_o, PyObject *sub_o, PyObject *v_o)
{
    if (PyMemoryView_Check(container_o)) {
        PyMemoryViewObject *mv = (PyMemoryViewObject *)container_o;
        if (__builtin_expect(
                (mv->flags & (_Py_MEMORYVIEW_RELEASED | _Py_MEMORYVIEW_PIL)) == 0 &&
                !mv->view.readonly &&
                mv->view.suboffsets == NULL &&
                mv->view.format != NULL, 1))
        {
            const char *fmt = mv->view.format;
            char f0 = (fmt[0] == '@' || fmt[0] == '=') ? fmt[1] : fmt[0];
            char f1 = (fmt[0] == '@' || fmt[0] == '=') ? fmt[2] : fmt[1];
            if (mv->view.ndim == 1 &&
                PyLong_CheckExact(sub_o) &&
                _PyLong_IsCompact((PyLongObject *)sub_o))
            {
                Py_ssize_t idx = _PyLong_CompactValue((PyLongObject *)sub_o);
                Py_ssize_t len = mv->view.shape[0];
                if (idx < 0) {
                    idx += len;
                }
                if (__builtin_expect(idx >= 0 && idx < len, 1)) {
                    char *ptr = (char *)mv->view.buf + idx * mv->view.strides[0];
                    if (f0 == 'd' && f1 == '\0' && mv->view.itemsize == (Py_ssize_t)sizeof(double)) {
                        double dval;
                        if (PyFloat_CheckExact(v_o)) {
                            dval = PyFloat_AS_DOUBLE(v_o);
                        }
                        else if (PyLong_CheckExact(v_o) && _PyLong_IsCompact((PyLongObject *)v_o)) {
                            dval = (double)_PyLong_CompactValue((PyLongObject *)v_o);
                        }
                        else {
                            return 0;
                        }
                        memcpy(ptr, &dval, sizeof(double));
                        return 1;
                    }
                    if ((f0 == 'q' || (f0 == 'l' && sizeof(long) == sizeof(int64_t))) &&
                        f1 == '\0' && mv->view.itemsize == (Py_ssize_t)sizeof(int64_t) &&
                        PyLong_CheckExact(v_o) && _PyLong_IsCompact((PyLongObject *)v_o))
                    {
                        int64_t ival = (int64_t)_PyLong_CompactValue((PyLongObject *)v_o);
                        memcpy(ptr, &ival, sizeof(int64_t));
                        return 1;
                    }
                    if (f0 == 'B' && f1 == '\0' && mv->view.itemsize == 1 &&
                        PyLong_CheckExact(v_o) && _PyLong_IsCompact((PyLongObject *)v_o))
                    {
                        Py_ssize_t ival = _PyLong_CompactValue((PyLongObject *)v_o);
                        if (__builtin_expect(ival >= 0 && ival <= 255, 1)) {
                            *(uint8_t *)ptr = (uint8_t)ival;
                            return 1;
                        }
                    }
                }
            }
            else if (mv->view.ndim == 2 &&
                     PyTuple_CheckExact(sub_o) &&
                     PyTuple_GET_SIZE(sub_o) == 2)
            {
                PyObject *i0 = PyTuple_GET_ITEM(sub_o, 0);
                PyObject *i1 = PyTuple_GET_ITEM(sub_o, 1);
                if (PyLong_CheckExact(i0) && _PyLong_IsCompact((PyLongObject *)i0) &&
                    PyLong_CheckExact(i1) && _PyLong_IsCompact((PyLongObject *)i1))
                {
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
                    if (__builtin_expect(r >= 0 && r < nr && c >= 0 && c < nc, 1)) {
                        char *ptr = (char *)mv->view.buf +
                                    r * mv->view.strides[0] +
                                    c * mv->view.strides[1];
                        if (f0 == 'd' && f1 == '\0' && mv->view.itemsize == (Py_ssize_t)sizeof(double)) {
                            double dval;
                            if (PyFloat_CheckExact(v_o)) {
                                dval = PyFloat_AS_DOUBLE(v_o);
                            }
                            else if (PyLong_CheckExact(v_o) && _PyLong_IsCompact((PyLongObject *)v_o)) {
                                dval = (double)_PyLong_CompactValue((PyLongObject *)v_o);
                            }
                            else {
                                return 0;
                            }
                            memcpy(ptr, &dval, sizeof(double));
                            return 1;
                        }
                        if ((f0 == 'q' || (f0 == 'l' && sizeof(long) == sizeof(int64_t))) &&
                            f1 == '\0' && mv->view.itemsize == (Py_ssize_t)sizeof(int64_t) &&
                            PyLong_CheckExact(v_o) && _PyLong_IsCompact((PyLongObject *)v_o))
                        {
                            int64_t ival = (int64_t)_PyLong_CompactValue((PyLongObject *)v_o);
                            memcpy(ptr, &ival, sizeof(int64_t));
                            return 1;
                        }
                    }
                }
            }
        }
        return 0;
    }
    if (PyByteArray_CheckExact(container_o)) {
        if (PyLong_CheckExact(sub_o) && _PyLong_IsCompact((PyLongObject *)sub_o) &&
            PyLong_CheckExact(v_o) && _PyLong_IsCompact((PyLongObject *)v_o))
        {
            Py_ssize_t idx = _PyLong_CompactValue((PyLongObject *)sub_o);
            Py_ssize_t len = PyByteArray_GET_SIZE(container_o);
            if (idx < 0) {
                idx += len;
            }
            Py_ssize_t ival = _PyLong_CompactValue((PyLongObject *)v_o);
            if (__builtin_expect(idx >= 0 && idx < len && ival >= 0 && ival <= 255, 1)) {
                PyByteArray_AS_STRING(container_o)[idx] = (char)(uint8_t)ival;
                return 1;
            }
        }
        return 0;
    }
    PyTypeObject *tp = Py_TYPE(container_o);
    if ((tp->tp_flags & Py_TPFLAGS_IMMUTABLETYPE) != 0 &&
        tp->tp_basicsize == (Py_ssize_t)sizeof(_PyEvalArrayObjectLayout) &&
        tp->tp_as_buffer != NULL &&
        tp->tp_name[0] == 'a' &&
        PyLong_CheckExact(sub_o) &&
        _PyLong_IsCompact((PyLongObject *)sub_o))
    {
        _PyEvalArrayObjectLayout *ao = (_PyEvalArrayObjectLayout *)container_o;
        Py_ssize_t idx = _PyLong_CompactValue((PyLongObject *)sub_o);
        Py_ssize_t len = Py_SIZE(ao);
        if (idx < 0) {
            idx += len;
        }
        if (__builtin_expect(idx >= 0 && idx < len && ao->ob_descr != NULL && ao->ob_descr->typecode[1] == '\0', 1)) {
            char tc = ao->ob_descr->typecode[0];
            if (tc == 'd' && ao->ob_descr->itemsize == (int)sizeof(double)) {
                if (PyFloat_CheckExact(v_o)) {
                    ((double *)ao->ob_item)[idx] = PyFloat_AS_DOUBLE(v_o);
                    return 1;
                }
                if (PyLong_CheckExact(v_o) && _PyLong_IsCompact((PyLongObject *)v_o)) {
                    ((double *)ao->ob_item)[idx] = (double)_PyLong_CompactValue((PyLongObject *)v_o);
                    return 1;
                }
            }
            else if ((tc == 'q' || (tc == 'l' && sizeof(long) == sizeof(int64_t))) &&
                     ao->ob_descr->itemsize == (int)sizeof(int64_t) &&
                     PyLong_CheckExact(v_o) && _PyLong_IsCompact((PyLongObject *)v_o))
            {
                ((int64_t *)ao->ob_item)[idx] = (int64_t)_PyLong_CompactValue((PyLongObject *)v_o);
                return 1;
            }
        }
    }
    if (_Py_mpmath_opt_enabled && _PyEval_TryFastMpmathMatrixSetItem(container_o, sub_o, v_o)) {
        return 1;
    }
    return 0;
}
