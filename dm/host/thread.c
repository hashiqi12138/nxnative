// Guest thread environment: gate slot = this thread's gate entry (guest_gate_stack); x18 slot cleared; tpidr_el0 slot = ELF TLS block; tpidrro_el0 slot = Horizon ThreadLocalRegion (0x200).
// The kernel owns two fields of the ThreadLocalRegion that the SDK reads: the current thread object at TLR[0x1f8] and, since Horizon/SDK 22, CurrentThreadHandle at TLR[0x110]
// (nn::os 22's InternalCriticalSection stores it as a mutex's owner word, compares it in IsLockedByCurrentThread, and passes it to svcArbitrateLock / svcWaitProcessWideKeyAtomic).
// Here each thread gets a zero-initialized object allocated and written in, and its handle once the thread table has one (guest_thread_set_handle)
#include "dm.h"
#include <sys/mman.h>
#if defined(DM_OHOS)
void dm_tsd_verify_thread(void);      // loader.c: the slot array must sit at the offset the key page recorded for every thread
#endif
#define TLS_SIZE 8192
#define TLR_SIZE 0x200
#define THREAD_OBJ_SIZE 0x400
static pthread_key_t g_keyown;   // raw pointers of the TLS block / thread-local region this thread allocated (see the end of guest_thread_init)
static pthread_once_t g_keyown_once = PTHREAD_ONCE_INIT;
static void own_free(void *p) { void **own = p; free(own[0]); free(own[1]); free(own); }
static void own_key_init(void) { if (pthread_key_create(&g_keyown, own_free)) die("cannot create the free key for thread-local blocks"); }
void guest_thread_init(void) {
#if defined(DM_OHOS)
    dm_tsd_verify_thread();
#endif
    dm_tsd_set(g_key18, 0);
    // The TLS block and the thread-local region are freed when the thread exits. The guest overwrites the slots of the TLS / thread-local-region keys (it sets its own thread pointer), so they cannot be freed by the current value in the key:
    // the raw pointers that were allocated are recorded separately on this file's own key g_keyown and freed by its destructor (key destructors run at pthread_exit, like crash.c's signal alternate stack; the destructor only calls free, which is safe on a guest thread's small stack too).
    // They used not to be freed: every short-lived thread the game started leaked 8192 + 0x200 + 0x400 = 9728 bytes. The thread-local region and the current thread object are one block (the SDK may also overwrite the TLR[0x1f8] slot)
    pthread_once(&g_keyown_once, own_key_init);
    void **own = calloc(2, sizeof *own); uint8_t *tlr = calloc(1, TLR_SIZE + THREAD_OBJ_SIZE);
    if (!own || !tlr) die("guest thread-local block allocation failed");
    own[0] = calloc(1, TLS_SIZE); own[1] = tlr;
    if (!own[0]) die("guest thread TLS block allocation failed");
    *(void **)(tlr + 0x1f8) = tlr + TLR_SIZE;               // current thread object
    dm_tsd_set(g_keytls, own[0]); dm_tsd_set(g_keytlr, tlr);
    void **prev = pthread_getspecific(g_keyown); if (prev) own_free(prev);   // re-initialised on the same thread: free the previous set first (the new one is what the slots now point to)
    pthread_setspecific(g_keyown, own);
}
// Horizon 22+ CurrentThreadHandle at TLR[0x110] (hle_thread.c's thr_t.handle, never 0: 0 is the owner word of an unlocked mutex).
// SDK 22's InternalCriticalSection writes this word into mutexes and passes it as the owner handle to ArbitrateLock: storing thr_t.id (0x51+) instead of thr_t.handle (0x1001+)
// made every contended SDK 22 mutex fail ArbitrateLock with InvalidHandle (0xE401) (docs/reference/threads.md).
// The slot goes through dm_tsd_get, not pthread_getspecific: g_keytlr is a slot number (loader.c writes 1..4 into the
// key page), and only Apple hands that number to pthread_setspecific. On OHOS the slots are this library's own thread-
// local array behind g_pk[], so pthread_getspecific(3) read an unrelated key and the write below went to a foreign
// address: the start stopped between "i setspecific" and "j setname" with the process alive and no further line
// (Fast Fusion, measured).
void guest_thread_set_handle(uint32_t handle) {
    uint8_t *tlr = dm_tsd_get(g_keytlr);
    if (tlr) *(uint32_t *)(tlr + 0x110) = handle;
}

// The stack region the SDK reads from the current-thread object: nn::os::detail::DebugImplByHorizon::GetCurrentStackInfo takes base/size at object+0x50/+0x58 (or through the
// object+0x70 pointer, which stays 0 here) and aborts when the current sp is in no registered region. On Horizon the kernel fills those fields; the host's stand-in object starts
// zeroed, so the main thread's region must be written here (a guest thread's SDK CreateThread overwrites TLR[0x1f8] with its own ThreadType, whose fields the SDK fills itself).
void guest_thread_set_stack(uint64_t base, uint64_t size) {
    uint8_t *tlr = dm_tsd_get(g_keytlr);
    if (!tlr) return;
    uint8_t *obj = tlr + TLR_SIZE;
    if (*(void **)(tlr + 0x1f8) != obj) return;   // the SDK already put its own ThreadType there
    *(uint64_t *)(obj + 0x50) = base;
    *(uint64_t *)(obj + 0x58) = size;
}
// Run fn on another stack (the guest main thread's, carved from the guest stack region): the old sp and the return address ride at the new stack top and are restored when fn returns.
// fn must not return through a longjmp past this frame; the guest exits through ExitThread / exit, or returns here normally.
void dm_run_on_stack(void *top, void (*fn)(void));
__asm__(
    ".text\n.p2align 2\n.globl " DM_ASM_SYM("dm_run_on_stack") "\n" DM_ASM_PRIVATE " " DM_ASM_SYM("dm_run_on_stack") "\n"
    DM_ASM_SYM("dm_run_on_stack") ":\n"
    "    stp x29, x30, [sp, #-16]!\n"
    "    mov x9, sp\n"
    "    mov sp, x0\n"
    "    stp x9, x30, [sp, #-16]!\n"
    "    blr x1\n"
    "    ldp x9, x30, [sp], #16\n"
    "    mov sp, x9\n"
    "    ldp x29, x30, [sp], #16\n"
    "    ret\n");

// Gate stacks (entry.S dm_gate): the SVC gate's register frame and the host's SVC handlers run on a stack of the thread's own, never below the guest's sp, as on Horizon, whose kernel leaves a
// thread's stack untouched during an SVC. Each thread holds a gate slot k: its KGATE slot points to entry.S stub k, which loads dm_gate_top[k]. A guest thread (hle_thread.c thread_main) runs
// its guest code on the guest stack the SDK gave it, so its gate stack is the rest of its own pthread stack (1 MB), below thread_main's frame: it lives exactly as long as the thread, which
// exits from inside an SVC (ExitThread → pthread_exit on the gate stack). The guest main thread runs its guest code on the guest stack region (main.c switches to it), so it gets a mapped stack, never freed
// (the process ends with it). The slot is released when the thread exits, after which another thread may take it with its own stack.
#define GATE_SLOTS 1024                 // = entry.S .rept count and dm_gate_top size
#define GATE_STACK_SIZE (1 << 20)       // = entry.S nesting check
extern uint64_t dm_gate_top[GATE_SLOTS];
extern const uint8_t dm_gate_stubs[];
static pthread_mutex_t g_gate_lock = PTHREAD_MUTEX_INITIALIZER;
static uint16_t g_gate_free[GATE_SLOTS]; static int g_gate_nfree = -1;
static pthread_key_t g_keygslot; static pthread_once_t g_gslot_once = PTHREAD_ONCE_INIT;
static void gslot_release(void *p) {   // key destructor (pthread_exit): slot + 1
    pthread_mutex_lock(&g_gate_lock); g_gate_free[g_gate_nfree++] = (uint16_t)((uintptr_t)p - 1); pthread_mutex_unlock(&g_gate_lock);
}
static void gslot_key_init(void) {
    if (pthread_key_create(&g_keygslot, gslot_release)) die("cannot create the gate slot key");
    if ((uintptr_t)dm_gate_top & 0xfff) die("gate stack table %p is not page-aligned (entry.S stubs address it with adrp alone)", (void *)dm_gate_top);
}
void dm_gate_nested(uint64_t sp) { die("SVC gate entered on its own gate stack (sp %#llx): a gate handler ran guest code", (unsigned long long)sp); }
__attribute__((noinline)) void guest_gate_stack(int own_stack) {
    pthread_once(&g_gslot_once, gslot_key_init);
    uint8_t *top;
    if (own_stack) top = (uint8_t *)__builtin_frame_address(0);   // this function's frame record: everything above it is the caller's frame, everything below is free once the guest runs elsewhere
    else {
        uint8_t *m = mmap(NULL, GATE_STACK_SIZE + 16384, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (m == MAP_FAILED || mprotect(m, 16384, PROT_NONE)) die("cannot map a gate stack (errno %d)", errno);   // guard page at the bottom
        top = m + 16384 + GATE_STACK_SIZE;
    }
    uintptr_t prev = (uintptr_t)pthread_getspecific(g_keygslot);
    int k;
    if (prev) k = (int)prev - 1;   // set again on the same thread: keep its slot
    else {
        pthread_mutex_lock(&g_gate_lock);
        if (g_gate_nfree < 0) { g_gate_nfree = 0; for (int i = GATE_SLOTS - 1; i >= 0; i--) g_gate_free[g_gate_nfree++] = (uint16_t)i; }
        if (!g_gate_nfree) die("more than %d threads with a gate stack", GATE_SLOTS);
        k = g_gate_free[--g_gate_nfree];
        pthread_mutex_unlock(&g_gate_lock);
        pthread_setspecific(g_keygslot, (void *)(uintptr_t)(k + 1));
    }
    dm_gate_top[k] = (uint64_t)(uintptr_t)top & ~15ull;
    dm_tsd_set(g_keygate, (void *)(dm_gate_stubs + 16 * k));
}
