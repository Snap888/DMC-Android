#ifndef DMC_EH32_H
#define DMC_EH32_H

#include <setjmp.h>
#include <stddef.h>
#include <stdint.h>

#include "cpu32.h"
#include "pe_loader32.h"

#ifdef __cplusplus
extern "C" {
#endif

/* =========================================================================
 * Per-Thread Win32 TEB / PEB / Guest Stack Layout (0x14000000..0x17FFFFFF)
 * ========================================================================= */
#define DMC_VA_PEB                  0x14004000u  /* Shared minimal Win32 PEB (4 KB) */
#define DMC_MAIN_TEB_VA             0x14000000u
#define DMC_MAIN_STACK_BOTTOM       0x14010000u
#define DMC_MAIN_STACK_SIZE         0x00500000u  /* 5 MB main thread guest stack */
#define DMC_MAIN_STACK_TOP          (DMC_MAIN_STACK_BOTTOM + DMC_MAIN_STACK_SIZE)

#define DMC_WORKER_SLOTS_BASE       0x14600000u
#define DMC_WORKER_TEB_RESERVE      0x00010000u  /* 64 KB per worker (TEB + TLS) */
#define DMC_WORKER_STACK_SIZE       0x00100000u  /* 1 MB per worker guest stack */
#define DMC_WORKER_SLOT_STRIDE      (DMC_WORKER_TEB_RESERVE + DMC_WORKER_STACK_SIZE)
#define DMC_MAX_WORKER_THREADS      55u          /* Slot 0 = main, Slots 1..55 = workers */
#define DMC_MAX_THREADS             (1u + DMC_MAX_WORKER_THREADS)

/* Win32 TEB Offsets (x86-32 NT_TIB / TEB ABI) */
#define DMC_TEB_OFF_SEH_HEAD        0x000u       /* fs:[0x00] ExceptionList */
#define DMC_TEB_OFF_STACK_BASE      0x004u       /* fs:[0x04] StackBase (top / high VA) */
#define DMC_TEB_OFF_STACK_LIMIT     0x008u       /* fs:[0x08] StackLimit (bottom / low VA) */
#define DMC_TEB_OFF_SELF            0x018u       /* fs:[0x18] Linear self pointer (guest VA) */
#define DMC_TEB_OFF_PID             0x020u       /* fs:[0x20] ClientId.UniqueProcess */
#define DMC_TEB_OFF_TID             0x024u       /* fs:[0x24] ClientId.UniqueThread */
#define DMC_TEB_OFF_STATIC_TLS_PTR  0x02Cu       /* fs:[0x2C] ThreadLocalStoragePointer */
#define DMC_TEB_OFF_PEB             0x030u       /* fs:[0x30] ProcessEnvironmentBlock */
#define DMC_TEB_OFF_LAST_ERROR      0x034u       /* fs:[0x34] LastErrorValue */
#define DMC_TEB_OFF_TLS_SLOTS       0xE10u       /* fs:[0xE10] TlsSlots[64] */
#define DMC_TEB_OFF_TLS_EXPANSION   0xF94u       /* fs:[0xF94] TlsExpansionSlots ptr */
#define DMC_TEB_OFF_STATIC_TLS_ARR  0x1800u      /* Pointer array pointed to by fs:[0x2C] */
#define DMC_TEB_OFF_TLS_EXP_BUF     0x2000u      /* 1024 extra TLS slots (4 KB) */
#define DMC_TEB_OFF_STATIC_TLS_DATA 0x8000u      /* Per-thread .tls copy (32 KB) */

#define DMC_TLS_PRIMARY_SLOTS       64u
#define DMC_TLS_EXPANSION_SLOTS     1024u
#define DMC_TLS_MAX_SLOTS           (DMC_TLS_PRIMARY_SLOTS + DMC_TLS_EXPANSION_SLOTS)
#define DMC_TLS_OUT_OF_INDEXES      0xFFFFFFFFu

/* Win32 Exception & Unwind Constants */
#define DMC_SEH_CHAIN_END           0xFFFFFFFFu
#define DMC_EXC_MSVC_CXX            0xE06D7363u
#define DMC_EH_FLAG_NONCONTINUABLE  0x00000001u
#define DMC_EH_FLAG_UNWINDING       0x00000002u
#define DMC_EH_FLAG_EXIT_UNWIND     0x00000004u
#define DMC_EH_FLAG_STACK_INVALID   0x00000008u
#define DMC_EH_FLAG_NESTED_CALL     0x00000010u
#define DMC_EH_FLAG_TARGET_UNWIND   0x00000020u
#define DMC_EH_FLAG_COLLIDED_UNWIND 0x00000040u
#define DMC_EH_UNWINDING_MASK       (DMC_EH_FLAG_UNWINDING | DMC_EH_FLAG_EXIT_UNWIND)

/* Win32 EXCEPTION_DISPOSITION values */
#define DMC_EXC_CONTINUE_EXECUTION  0u
#define DMC_EXC_CONTINUE_SEARCH     1u
#define DMC_EXC_NESTED_EXCEPTION    2u
#define DMC_EXC_COLLIDED_UNWIND     3u

/* Sentinel return address pushed when invoking guest funclets / handlers */
#define DMC_EH_FUNCLET_RET_VA       0x0000FFFCu

/* SafeSEH lookup outcomes */
typedef enum {
    DMC_SAFESEH_REJECTED    = 0,
    DMC_SAFESEH_VALID_TABLE = 1,
    DMC_SAFESEH_VALID_HLE   = 2,
    DMC_SAFESEH_NO_TABLE    = 3
} dmc_safeseh_result_t;

/* C stack unwind checkpoint frame for guest SEH/C++ EH recovery */
typedef struct dmc_eh_frame {
    struct dmc_eh_frame *prev;
    uint32_t             reg_node_va;  /* Guest fs:[0] registration node VA (0 = wildcard barrier) */
    uint32_t             frame_ebp;    /* Guest EBP of protected frame */
    jmp_buf              jb;
    uint32_t             resume_va;    /* Filled by unwinder: guest VA to resume execution */
    uint32_t             caught_code;  /* Exception code that triggered longjmp */
    uint32_t             exc_obj_va;   /* C++ exception object VA (if MSVC C++ throw) */
    uint32_t             throw_info_va;/* C++ ThrowInfo VA (if MSVC C++ throw) */
} dmc_eh_frame_t;

#define DMC_EH_MAX_EXC_STACK 16u

typedef struct {
    uint32_t exc_obj_va;
    uint32_t throw_info_va;
} dmc_cxx_exc_entry_t;

typedef struct dmc_thread_ctx {
    int                  in_use;
    uint32_t             slot_index;   /* 0 = main thread, 1..55 = workers */
    uint32_t             tid;
    uint32_t             teb_va;
    uint32_t             stack_bottom;
    uint32_t             stack_top;
    CPU                 *cpu;
    dmc_eh_frame_t      *eh_frame_top;
    dmc_cxx_exc_entry_t  exc_stack[DMC_EH_MAX_EXC_STACK];
    uint32_t             exc_depth;
    uint32_t             cxx_throw_count;
    uint32_t             seh_raise_count;
    uint32_t             unhandled_count;
    int                  rethrow_pending;
    jmp_buf              exit_jb;
    int                  has_exit_jb;
    uint32_t             exit_code;
} dmc_thread_ctx_t;

void dmc_thread_exit_current(uint32_t exit_code);

/* =========================================================================
 * TEB / Thread / TLS System Lifecycle
 * ========================================================================= */
int  dmc_teb_system_init(const dmc_guest_arena_t *arena);
void dmc_teb_system_destroy(void);

/* Acquire/release guest TEB + stack slot (is_main=1 for main thread slot 0). */
dmc_thread_ctx_t *dmc_thread_acquire(int is_main);
void              dmc_thread_release(dmc_thread_ctx_t *tctx);

/* Bind thread context to OS thread-local pointer and initialize CPU registers
 * (esp, ebp, fs_base, fpu_cw, mxcsr). */
void              dmc_thread_bind(dmc_thread_ctx_t *tctx, CPU *c);
dmc_thread_ctx_t *dmc_thread_current(void);

/* Win32 Dynamic TLS (stored directly in guest TEB at fs:[0xE10] / expansion) */
uint32_t dmc_tls_alloc(void);
int      dmc_tls_free(uint32_t idx);
uint32_t dmc_tls_get(CPU *c, uint32_t idx);
int      dmc_tls_set(CPU *c, uint32_t idx, uint32_t val);

/* Win32 LastError (fs:[0x34]) */
uint32_t dmc_teb_get_last_error(const CPU *c);
void     dmc_teb_set_last_error(CPU *c, uint32_t err);

/* =========================================================================
 * SafeSEH Table & Custom Handler Registration
 * ========================================================================= */
int                  dmc_eh_load_safeseh_tables(const dmc_guest_arena_t *arena);
dmc_safeseh_result_t dmc_eh_check_safeseh(uint32_t handler_va);
uint32_t             dmc_eh_safeseh_total_handlers(void);

/* Register an explicit handler_va -> FuncInfo VA mapping (optional accelerator
 * or for synthetic C++ frames whose stub bytes aren't in .text). */
int  dmc_eh_register_cxx_handler(uint32_t handler_va, uint32_t func_info_va);
void dmc_eh_clear_custom_handlers(void);

/* Push / pop C-stack checkpoint frame for longjmp recovery on throw/SEH. */
void dmc_eh_push_frame(dmc_thread_ctx_t *tctx,
                       dmc_eh_frame_t *frame,
                       uint32_t reg_node_va,
                       uint32_t frame_ebp);
void dmc_eh_pop_frame(dmc_thread_ctx_t *tctx, dmc_eh_frame_t *frame);

/* =========================================================================
 * MSVC 2010 __CxxFrameHandler3 & Win32 SEH4 Runtime Operations
 * ========================================================================= */

/* MSVCR100!_CxxThrowException(pExceptionObject, pThrowInfo) */
void dmc_eh_cxx_throw(CPU *c, uint32_t exc_obj_va, uint32_t throw_info_va);

/* KERNEL32!RaiseException(dwExceptionCode, dwExceptionFlags, nArgs, lpArgs) */
void dmc_eh_raise_exception(CPU *c,
                            uint32_t code,
                            uint32_t flags,
                            uint32_t nparams,
                            uint32_t args_va);

/* NTDLL/KERNEL32!RtlUnwind(TargetFrame, TargetIp, ExceptionRecord, ReturnValue) */
void dmc_eh_rtl_unwind(CPU *c,
                       uint32_t target_frame,
                       uint32_t target_ip,
                       uint32_t er_va,
                       uint32_t ret_val);

/* MSVCR90/MSVCR100!_except_handler4_common(CookiePtr, CookieCheckFn, ER, Reg, Ctx, DispCtx) */
uint32_t dmc_eh_except_handler4_common(CPU *c,
                                       uint32_t cookie_ptr_va,
                                       uint32_t cookie_check_va,
                                       uint32_t er_va,
                                       uint32_t reg_va,
                                       uint32_t ctx_va,
                                       uint32_t disp_ctx_va);

/* MSVCR90/MSVCR100!_local_unwind4(CookiePtr, Reg, StopTryLevel) */
void dmc_eh_local_unwind4(CPU *c,
                          uint32_t cookie_ptr_va,
                          uint32_t reg_va,
                          int32_t stop_level);

/* MSVCR!_local_unwind2(Reg, StopTryLevel) for legacy EH3 SEH frames */
void dmc_eh_local_unwind2(CPU *c,
                          uint32_t reg_va,
                          int32_t stop_level);

/* Direct helper to run a guest C++ frame's UnwindMap destructors from cur_state
 * down to stop_state (exclusive). */
void dmc_eh_unwind_cxx_frame(CPU *c,
                             uint32_t reg_node_va,
                             uint32_t func_info_va,
                             int32_t stop_state);

#ifdef __cplusplus
}
#endif

#endif /* DMC_EH32_H */
