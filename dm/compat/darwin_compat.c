// Android port: the Darwin / Mach calls the host makes, on Linux and bionic (headers in dm/android/compat/include).
//
// ── Signal-safety contract for this file ────────────────────────────────────────────────────────────────────────
// These are stand-ins for another platform's API, and the crash path calls them: page_writable <- on_fault <-
// on_crash, plus crash_off's address formatting and the register/stack reads of a report. Whatever runs there must
// be async-signal-safe, which rules out malloc (fopen/fgets/fclose are built on it), stdio locks, and the dynamic
// loader's lock (dladdr). A thread holding any of those when the fault arrives leaves the crash report stuck, and
// the system then freezes and aborts the process - the report shows the lines written before the stall and nothing
// after, which reads like "the crash handler never ran".
//
// Three functions of this port lost a crash report that way (Fast Fusion, one at a time):
//   - region_at used fopen("/proc/self/maps"): malloc's heap lock. Now open/read/close.
//   - crash_off called dladdr for addresses outside every guest module: the loader's lock. Now skipped when the
//     guest module table has the address, and skippable entirely with DM_VK_CRASH_NO_DLADDR=1.
//   - crash.c's stderr shim left fputs unmapped while stderr is ((FILE*)0): fputs dereferenced the null FILE.
//
// So, before adding a call to this file that the crash path reaches, ask which of these it does and keep it out:
// malloc/free/calloc/realloc, fopen/fdopen/fclose/fgets/fread/fwrite on a FILE*, printf/puts on a FILE*,
// dladdr/dlopen/dlsym, pthread_mutex_lock on a lock another thread may hold, syslog, getenv (may malloc).
// Safe here and used by the fault path: open/read/close/write (raw syscalls), mprotect/mmap/munmap,
// process_vm_readv, clock_gettime, getpid/gettid, and pure memory reads (module_of's table walk).
// Functions below marked "fault path" are held to this; the rest (mmap-based vm_remap, file-copy helpers) are not
// reachable from a signal handler and are free to allocate.
#include <mach/mach.h>
#include <mach-o/getsect.h>
#include <pthread/qos.h>
#include <CoreFoundation/CoreFoundation.h>
#include <sys/clonefile.h>
#include <sys/sysctl.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/futex.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

// ---------------- ports ----------------
mach_port_t mach_task_self(void) { return getpid(); }
mach_port_t mach_thread_self(void) { return gettid(); }
kern_return_t mach_port_deallocate(task_t task, mach_port_t name) { (void)task; (void)name; return KERN_SUCCESS; }
mach_port_t pthread_mach_thread_np(pthread_t t) { return pthread_gettid_np(t); }
int pthread_threadid_np(pthread_t t, uint64_t *id) { *id = (uint64_t)(t ? pthread_gettid_np(t) : gettid()); return 0; }
int dm_setname_self(const char *name) { char n[16]; snprintf(n, sizeof n, "%s", name); return pthread_setname_np(pthread_self(), n); }
static int stack_of(pthread_t t, uint8_t **lo, size_t *size) {
    pthread_attr_t a; if (pthread_getattr_np(t, &a)) return -1;
    void *p; int r = pthread_attr_getstack(&a, &p, size); pthread_attr_destroy(&a); *lo = p; return r;
}
void *pthread_get_stackaddr_np(pthread_t t) { uint8_t *lo; size_t n; return stack_of(t, &lo, &n) ? NULL : lo + n; }
size_t pthread_get_stacksize_np(pthread_t t) { uint8_t *lo; size_t n; return stack_of(t, &lo, &n) ? 0 : n; }

// ---------------- memory ----------------
// A read that fails instead of faulting: the kernel copies through the page tables and reports EFAULT for an unmapped address
// fault path: crash.c's register and stack reads use this to touch a guest address without faulting. process_vm_readv
// is a raw syscall, so it is safe in a signal handler; the kernel copies through the page tables and reports EFAULT.
kern_return_t vm_read_overwrite(task_t task, vm_address_t addr, vm_size_t size, vm_address_t data, vm_size_t *outsize) {
    (void)task;
    struct iovec l = {(void *)data, size}, r = {(void *)addr, size};
    ssize_t n = process_vm_readv(getpid(), &l, 1, &r, 1, 0);
    if (n < 0) { if (outsize) *outsize = 0; return KERN_INVALID_ADDRESS; }
    if (outsize) *outsize = (vm_size_t)n;
    return (vm_size_t)n == size ? KERN_SUCCESS : KERN_INVALID_ADDRESS;
}
// Safe guest memory write used by hle_cheats.c: fails with KERN_INVALID_ADDRESS instead of SIGSEGV on unmapped/read-only pages.
kern_return_t vm_write(task_t task, vm_address_t addr, vm_offset_t data, mach_msg_type_number_t count) {
    (void)task;
    struct iovec l = {(void *)data, (size_t)count}, r = {(void *)addr, (size_t)count};
    ssize_t n = process_vm_writev(getpid(), &l, 1, &r, 1, 0);
    if (n < 0) return KERN_INVALID_ADDRESS;
    return (mach_msg_type_number_t)n == count ? KERN_SUCCESS : KERN_INVALID_ADDRESS;
}
kern_return_t vm_allocate(task_t task, vm_address_t *addr, vm_size_t size, int flags) {
    (void)task;
    void *hint = (flags & VM_FLAGS_ANYWHERE) ? NULL : (void *)*addr;
    void *p = mmap(hint, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | (hint ? MAP_FIXED : 0), -1, 0);
    if (p == MAP_FAILED) return KERN_NO_SPACE;
    *addr = (vm_address_t)p; return KERN_SUCCESS;
}
kern_return_t vm_deallocate(task_t task, vm_address_t addr, vm_size_t size) { (void)task; return munmap((void *)addr, size) ? KERN_INVALID_ADDRESS : KERN_SUCCESS; }
static int prot_of(const char *perm) { return (perm[0] == 'r' ? VM_PROT_READ : 0) | (perm[1] == 'w' ? VM_PROT_WRITE : 0) | (perm[2] == 'x' ? VM_PROT_EXECUTE : 0); }
// the region containing addr, or the next one above it (as Mach answers), from /proc/self/maps
// page_writable calls this through the crash handler's fault hook, so it runs in signal-handler context: open(2) and
// read(2) only. fopen would malloc (a heap lock held by the crashed thread hangs the handler: Fast Fusion re-entered
// on_crash hundreds of times and never wrote a report), and the first-found b > addr answer is what Mach gives - the
// caller tells "contains" from va > pg.
// fault path: page_writable <- on_fault <- on_crash calls this through vm_region_64. open/read/close only.
static int region_at(uint64_t addr, uint64_t *lo, uint64_t *hi, int *prot, int *shared) {
    int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC); if (fd < 0) return -1;
    char line[512]; int ln = 0, found = -1;
    for (;;) {
        char c;
        ssize_t r = read(fd, &c, 1);          // one byte at a time: /proc is not seekable backwards, and a maps
        if (r <= 0) break;                     // line is never near 512 B, so this costs little and allocates nothing
        if (c != '\n') {
            if (ln + 1 < (int)sizeof line) line[ln++] = c;
            continue;
        }
        line[ln] = 0; ln = 0;
        unsigned long long a, b; char perm[8];
        if (sscanf(line, "%llx-%llx %7s", &a, &b, perm) == 3 && b > addr) {
            *lo = a; *hi = b; *prot = prot_of(perm); *shared = perm[3] == 's'; found = 0; break;
        }
    }
    close(fd); return found;
}
kern_return_t vm_region_64(task_t task, vm_address_t *addr, vm_size_t *size, vm_region_flavor_t flavor, vm_region_info_t info, mach_msg_type_number_t *count, mach_port_t *obj) {
    (void)task; (void)count; uint64_t lo, hi; int prot, shared;
    if (flavor != VM_REGION_BASIC_INFO_64 || region_at(*addr, &lo, &hi, &prot, &shared)) return KERN_INVALID_ADDRESS;
    vm_region_basic_info_data_64_t *bi = (vm_region_basic_info_data_64_t *)info; memset(bi, 0, sizeof *bi);
    bi->protection = prot; bi->max_protection = VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE; bi->shared = shared;
    *addr = (vm_address_t)lo; *size = (vm_size_t)(hi - lo); if (obj) *obj = 0;
    return KERN_SUCCESS;
}
kern_return_t mach_vm_region(task_t task, mach_vm_address_t *addr, mach_vm_size_t *size, vm_region_flavor_t flavor, vm_region_info_t info, mach_msg_type_number_t *count, mach_port_t *obj) {
    vm_address_t a = (vm_address_t)*addr; vm_size_t s = 0;
    kern_return_t r = vm_region_64(task, &a, &s, flavor, info, count, obj); *addr = a; *size = s; return r;
}
// Mapping the same pages at a second address needs shared memory; private anonymous memory (what the host maps) cannot be aliased on Linux.
// copy=TRUE (a snapshot at the target) is an eager copy into fresh pages
kern_return_t vm_remap(task_t target, vm_address_t *addr, vm_size_t size, vm_address_t mask, int flags, task_t src_task, vm_address_t src, boolean_t copy,
                       vm_prot_t *cur, vm_prot_t *max, vm_inherit_t inherit) {
    (void)target; (void)mask; (void)src_task; (void)inherit;
    if (!copy) return KERN_NOT_SUPPORTED;
    void *hint = (flags & VM_FLAGS_ANYWHERE) ? NULL : (void *)*addr;
    void *p = mmap(hint, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | (hint ? MAP_FIXED : 0), -1, 0);
    if (p == MAP_FAILED) return KERN_NO_SPACE;
    memcpy(p, (void *)src, size);
    *addr = (vm_address_t)p; if (cur) *cur = VM_PROT_READ | VM_PROT_WRITE; if (max) *max = VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE;
    return KERN_SUCCESS;
}
kern_return_t mach_vm_remap(task_t target, mach_vm_address_t *addr, mach_vm_size_t size, mach_vm_address_t mask, int flags, task_t src_task, mach_vm_address_t src,
                            boolean_t copy, vm_prot_t *cur, vm_prot_t *max, vm_inherit_t inherit) {
    vm_address_t a = (vm_address_t)*addr;
    kern_return_t r = vm_remap(target, &a, (vm_size_t)size, (vm_address_t)mask, flags, src_task, (vm_address_t)src, copy, cur, max, inherit);
    *addr = a; return r;
}
// The 64-bit names exist on the Mac as their own entry points; here they are the vm_* ones. hle_album.c and
// hle_exl.c (upstream) call mach_vm_deallocate, so the compat layer has to answer it or those two do not build.
kern_return_t mach_vm_deallocate(task_t task, mach_vm_address_t addr, mach_vm_size_t size) {
    return vm_deallocate(task, (vm_address_t)addr, (vm_size_t)size);
}

// ---------------- thread and task information ----------------
static clockid_t thread_cpu_clock(pid_t tid) { return (clockid_t)((~(unsigned)tid << 3) | 6); }   // the kernel's per-thread CPU clock (CPUCLOCK_SCHED of that thread)
static char thread_state_char(pid_t tid) {
    char p[64], b[512]; snprintf(p, sizeof p, "/proc/self/task/%d/stat", tid);
    int fd = open(p, O_RDONLY | O_CLOEXEC); if (fd < 0) return '?';
    ssize_t n = read(fd, b, sizeof b - 1); close(fd); if (n <= 0) return '?'; b[n] = 0;
    char *e = strrchr(b, ')'); return e && e[1] && e[2] ? e[2] : '?';
}
kern_return_t thread_info(thread_act_t t, thread_flavor_t flavor, thread_info_t out, mach_msg_type_number_t *count) {
    (void)count; struct timespec ts;
    if (clock_gettime(thread_cpu_clock(t), &ts)) return KERN_INVALID_ARGUMENT;
    char st = thread_state_char(t);
    if (flavor == THREAD_BASIC_INFO) {
        thread_basic_info_data_t *bi = (thread_basic_info_data_t *)out; memset(bi, 0, sizeof *bi);
        bi->user_time.seconds = (integer_t)ts.tv_sec; bi->user_time.microseconds = (integer_t)(ts.tv_nsec / 1000);   // user + system together: the kernel's clock does not split them
        bi->run_state = st == 'R' ? TH_STATE_RUNNING : TH_STATE_WAITING;
        return KERN_SUCCESS;
    }
    if (flavor == THREAD_EXTENDED_INFO) {
        thread_extended_info_data_t *xi = (thread_extended_info_data_t *)out; memset(xi, 0, sizeof *xi);
        xi->pth_user_time = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec; xi->pth_run_state = st == 'R' ? TH_STATE_RUNNING : TH_STATE_WAITING;
        xi->pth_curpri = xi->pth_priority = -getpriority(PRIO_PROCESS, (id_t)t);
        return KERN_SUCCESS;
    }
    if (flavor == THREAD_IDENTIFIER_INFO) {
        thread_identifier_info_data_t *ii = (thread_identifier_info_data_t *)out; memset(ii, 0, sizeof *ii);
        ii->thread_id = (uint64_t)t;   // the port is the Linux tid (hle_nvn.c rt_retire compares it against the recorded tid)
        return KERN_SUCCESS;
    }
    return KERN_INVALID_ARGUMENT;
}
kern_return_t mach_vm_protect(task_t task, mach_vm_address_t addr, mach_vm_size_t size, boolean_t set_max, vm_prot_t prot) {
    (void)task; (void)set_max;   // no max-protection concept on Linux: mprotect the current protection
    if (mprotect((void *)(uintptr_t)addr, (size_t)size, prot) != 0) return KERN_PROTECTION_FAILURE;
    return KERN_SUCCESS;
}
kern_return_t task_info(task_t task, task_flavor_t flavor, task_info_t out, mach_msg_type_number_t *count) {
    (void)task; (void)count;
    if (flavor != TASK_VM_INFO) return KERN_FAILURE;   // no energy / power accounting for apps on Linux
    task_vm_info_data_t *vi = (task_vm_info_data_t *)out; memset(vi, 0, sizeof *vi);
    FILE *f = fopen("/proc/self/statm", "re"); unsigned long long vsz = 0, rss = 0;
    if (!f) return KERN_FAILURE;
    int ok = fscanf(f, "%llu %llu", &vsz, &rss) == 2; fclose(f);
    if (!ok) return KERN_FAILURE;
    uint64_t pg = (uint64_t)sysconf(_SC_PAGESIZE);
    vi->virtual_size = vsz * pg; vi->resident_size = vi->phys_footprint = vi->internal = rss * pg; vi->page_size = (integer_t)pg;
    return KERN_SUCCESS;
}
kern_return_t task_threads(task_t task, thread_act_array_t *list, mach_msg_type_number_t *count) {
    (void)task;
    DIR *d = opendir("/proc/self/task"); if (!d) return KERN_FAILURE;
    size_t cap = 4096; mach_port_t *a = mmap(NULL, cap * sizeof *a, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);   // freed by vm_deallocate (munmap)
    if (a == MAP_FAILED) { closedir(d); return KERN_NO_SPACE; }
    unsigned n = 0; struct dirent *e;
    while ((e = readdir(d)) && n < cap) if (e->d_name[0] >= '0' && e->d_name[0] <= '9') a[n++] = atoi(e->d_name);
    closedir(d); *list = a; *count = n; return KERN_SUCCESS;
}
// Time-constraint (real-time) thread policy. Android has no such class for apps, so the port reported
// KERN_NOT_SUPPORTED and every frame thread kept its nice value. HarmonyOS does have one: OH_QoS_SetThreadQoS
// (qos/qos.h, API 12) raises the calling thread's scheduling class, and QOS_DEADLINE_REQUEST is the level that
// matches what this policy asks for (a deadline the thread must meet each period). Measured on the device
// (2026-11-16): with the policy unsupported, Breath of the Wild ran at 21 fps with a steady 52.5 ms frame and the
// acquire thread declared its 16.667 ms period in vain every frame.
//
// Only the calling thread can be raised: OH_QoS_SetThreadQoS acts on the current thread, while the policy here
// names a thread by port. The host calls this from each frame thread about itself (hle_nvn.c rt_declare runs on the
// thread), so the common case is exact; for another thread's port it reports KERN_NOT_SUPPORTED as before rather
// than raising the wrong thread.
#if defined(DM_OHOS)
#include <qos/qos.h>
#endif
// HarmonyOS: OH_QoS_SetThreadQoS acts on the CALLING thread, and there is no port-to-thread mapping here to address
// another one. The host only calls this from the thread it means (hle_nvn.c's rt_declare runs on the frame thread
// about itself), so the call is made without comparing `thread`: on this platform the port comes from
// pthread_mach_thread_np, which does not return a pthread_t, so a comparison would never match.
int thread_policy_set(int thread, thread_policy_flavor_t flavor, thread_policy_t policy, unsigned count) {
    (void)policy; (void)count; (void)thread;
#if defined(DM_OHOS)
    if (flavor == THREAD_TIME_CONSTRAINT_POLICY) {
        // USER_INTERACTIVE, not DEADLINE_REQUEST. Both raise the thread, but the device's scheduler demotes a
        // DEADLINE_REQUEST thread again almost at once when it keeps missing its deadline: measured on the device
        // (2026-11-16), the replay thread reported "demoted in 300 of 300 frames" under DEADLINE_REQUEST, i.e. the
        // class was granted and then taken away every frame. USER_INTERACTIVE is the class the UI thread itself
        // runs at, so it holds; the frame threads are the work the user is waiting on, which is what the class means.
        return OH_QoS_SetThreadQoS(QOS_USER_INTERACTIVE) == 0 ? KERN_SUCCESS : KERN_NOT_SUPPORTED;
    }
    if (flavor == THREAD_STANDARD_POLICY) {
        // Back to ordinary scheduling: the host demotes a frame thread when its period moves or it no longer needs
        // the deadline.
        OH_QoS_ResetThreadQoS();
        return KERN_SUCCESS;
    }
#else
    (void)flavor;
#endif
    return KERN_NOT_SUPPORTED;
}
int thread_policy_get(int thread, thread_policy_flavor_t flavor, thread_policy_t policy, unsigned *count, int *get_default) {
    (void)thread; (void)flavor; (void)count; if (get_default) *get_default = 1;
    memset(policy, 0, sizeof(thread_time_constraint_policy_data_t)); return KERN_NOT_SUPPORTED;
}

// ---------------- thread suspension (thread dumps) ----------------
// thread_suspend sends SIG_PARK; the target's handler (on its signal stack) records its registers and waits on a futex until thread_resume.
// A thread blocked in a system call is interrupted there; SA_RESTART resumes the call afterwards.
#define MAX_PARK 64
typedef struct { _Atomic int tid; _Atomic int state; arm_thread_state64_t regs; } park_t;   // state: 1 asked, 2 parked, 3 released
static park_t g_park[MAX_PARK];
static int sig_park(void) { return SIGRTMIN + 5; }
static long futex(_Atomic int *a, int op, int v, const struct timespec *t) { return syscall(SYS_futex, a, op, v, t, NULL, 0); }
static park_t *park_of(pid_t tid) { for (int i = 0; i < MAX_PARK; i++) if (atomic_load(&g_park[i].tid) == tid) return &g_park[i]; return NULL; }
static void on_park(int sig, siginfo_t *si, void *uc_) {
    (void)sig; (void)si; int e = errno;
    park_t *p = park_of(gettid());
    if (p && atomic_load(&p->state) == 1) {
        ucontext_t *uc = uc_; memcpy(&p->regs, &uc->uc_mcontext.regs[0], sizeof p->regs);   // x0..x28, fp, lr, sp, pc, pstate: Darwin's order (see dm_uc.h)
        atomic_store(&p->state, 2); futex(&p->state, FUTEX_WAKE_PRIVATE, 1, NULL);
        while (atomic_load(&p->state) == 2) futex(&p->state, FUTEX_WAIT_PRIVATE, 2, NULL);
    }
    errno = e;
}
static void park_install_once(void) {
    struct sigaction sa = {0}; sa.sa_sigaction = on_park; sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART; sigfillset(&sa.sa_mask); sigaction(sig_park(), &sa, NULL);
}
static void park_install(void) { static pthread_once_t once = PTHREAD_ONCE_INIT; pthread_once(&once, park_install_once); }
kern_return_t thread_suspend(thread_act_t t) {
    park_install();
    if (t == gettid()) return KERN_INVALID_ARGUMENT;
    park_t *p = NULL;
    for (int i = 0; i < MAX_PARK && !p; i++) { int z = 0; if (atomic_compare_exchange_strong(&g_park[i].tid, &z, t)) p = &g_park[i]; }
    if (!p) return KERN_NO_SPACE;
    atomic_store(&p->state, 1);
    if (syscall(SYS_tgkill, getpid(), t, sig_park())) { atomic_store(&p->state, 0); atomic_store(&p->tid, 0); return KERN_INVALID_ARGUMENT; }
    struct timespec to = {0, 200000000};   // 200 ms: a thread that never reaches the handler (signal blocked) is not dumped
    while (atomic_load(&p->state) == 1) if (futex(&p->state, FUTEX_WAIT_PRIVATE, 1, &to) && errno == ETIMEDOUT) break;
    int s = 1;
    if (atomic_compare_exchange_strong(&p->state, &s, 0)) { atomic_store(&p->tid, 0); return KERN_FAILURE; }   // not parked: withdraw the request
    return KERN_SUCCESS;
}
kern_return_t thread_get_state(thread_act_t t, thread_flavor_t flavor, thread_state_t out, mach_msg_type_number_t *count) {
    (void)count; park_t *p = park_of(t);
    if (flavor != ARM_THREAD_STATE64 || !p || atomic_load(&p->state) != 2) return KERN_INVALID_ARGUMENT;
    memcpy(out, &p->regs, sizeof p->regs); return KERN_SUCCESS;
}
kern_return_t thread_resume(thread_act_t t) {
    park_t *p = park_of(t); if (!p) return KERN_INVALID_ARGUMENT;
    atomic_store(&p->state, 3); futex(&p->state, FUTEX_WAKE_PRIVATE, 1, NULL);
    atomic_store(&p->tid, 0); return KERN_SUCCESS;
}

// ---------------- QoS classes → nice values ----------------
static __thread qos_class_t t_qos = QOS_CLASS_DEFAULT;
static int qos_nice(qos_class_t q) {
    switch (q) { case QOS_CLASS_USER_INTERACTIVE: return -10; case QOS_CLASS_USER_INITIATED: return -4; case QOS_CLASS_UTILITY: return 4; case QOS_CLASS_BACKGROUND: return 10; default: return 0; }
}
int pthread_set_qos_class_self_np(qos_class_t q, int rel) {
    (void)rel; t_qos = q;
    setpriority(PRIO_PROCESS, (id_t)gettid(), qos_nice(q));   // apps may not go below their limit: then the thread keeps its nice value
    return 0;
}
int pthread_get_qos_class_np(pthread_t t, qos_class_t *q, int *rel) { (void)t; if (q) *q = t_qos; if (rel) *rel = 0; return 0; }
qos_class_t qos_class_self(void) { return t_qos; }

// ---------------- sections ----------------
const struct mach_header_64 _mh_execute_header = {0xfeedfacf};
#define SECT(n) extern const uint8_t __start_##n[] __attribute__((weak, visibility("hidden"))); extern const uint8_t __stop_##n[] __attribute__((weak, visibility("hidden")));
SECT(swhle) SECT(swforce) SECT(swnvn) SECT(swsf)
uint8_t *getsectiondata(const struct mach_header_64 *mh, const char *seg, const char *sect, unsigned long *size) {
    (void)mh; (void)seg;
    const uint8_t *a = NULL, *b = NULL;
    if (!strcmp(sect, "swhle")) { a = __start_swhle; b = __stop_swhle; }
    else if (!strcmp(sect, "swforce")) { a = __start_swforce; b = __stop_swforce; }
    else if (!strcmp(sect, "swnvn")) { a = __start_swnvn; b = __stop_swnvn; }
    else if (!strcmp(sect, "swsf")) { a = __start_swsf; b = __stop_swsf; }
    if (!a || !b) { if (size) *size = 0; return NULL; }
    if (size) *size = (unsigned long)(b - a);
    return (uint8_t *)a;
}

// ---------------- CFDictionary (pointer keys, no callbacks) ----------------
struct dm_cfdict { size_t cap, n; const void **k, **v; };
static const void *const TOMB = (const void *)1;
static size_t slot_of(const struct dm_cfdict *d, const void *key) {
    uintptr_t h = (uintptr_t)key; h ^= h >> 33; h *= 0xff51afd7ed558ccdull; h ^= h >> 33;
    return (size_t)h & (d->cap - 1);
}
CFMutableDictionaryRef CFDictionaryCreateMutable(CFAllocatorRef a, CFIndex cap, const void *kcb, const void *vcb) {
    (void)a; (void)cap; (void)kcb; (void)vcb;
    struct dm_cfdict *d = calloc(1, sizeof *d); d->cap = 64; d->k = calloc(d->cap, sizeof *d->k); d->v = calloc(d->cap, sizeof *d->v); return d;
}
static size_t find(const struct dm_cfdict *d, const void *key) {   // the key's slot, or cap when absent
    for (size_t i = slot_of(d, key), n = 0; n < d->cap; i = (i + 1) & (d->cap - 1), n++) { if (!d->k[i]) return d->cap; if (d->k[i] == key) return i; }
    return d->cap;
}
const void *CFDictionaryGetValue(CFDictionaryRef d, const void *key) { size_t i = find(d, key); return i < d->cap ? d->v[i] : NULL; }
static void put(struct dm_cfdict *d, const void *key, const void *value) {
    size_t i = slot_of(d, key);
    while (d->k[i] && d->k[i] != TOMB) i = (i + 1) & (d->cap - 1);
    d->k[i] = key; d->v[i] = value; d->n++;
}
void CFDictionarySetValue(CFMutableDictionaryRef d, const void *key, const void *value) {
    size_t i = find(d, key); if (i < d->cap) { d->v[i] = value; return; }
    if (2 * (d->n + 1) > d->cap) {   // grow (tombstones are dropped)
        size_t oc = d->cap; const void **ok = d->k, **ov = d->v;
        d->cap *= 2; d->n = 0; d->k = calloc(d->cap, sizeof *d->k); d->v = calloc(d->cap, sizeof *d->v);
        for (size_t j = 0; j < oc; j++) if (ok[j] && ok[j] != TOMB) put(d, ok[j], ov[j]);
        free(ok); free(ov);
    }
    put(d, key, value);
}
void CFDictionaryRemoveValue(CFMutableDictionaryRef d, const void *key) { size_t i = find(d, key); if (i < d->cap) { d->k[i] = TOMB; d->v[i] = NULL; d->n--; } }
CFIndex CFDictionaryGetCount(CFDictionaryRef d) { return (CFIndex)d->n; }

// ---------------- clonefile / renamex_np ----------------
static int copy_file(const char *src, const char *dst, mode_t mode) {
    int in = open(src, O_RDONLY | O_CLOEXEC); if (in < 0) return -1;
    int out = open(dst, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode & 07777);
    if (out < 0) { int e = errno; close(in); errno = e; return -1; }
    char buf[1 << 16]; ssize_t n; int r = 0;
    while ((n = read(in, buf, sizeof buf)) > 0) for (ssize_t o = 0; o < n;) { ssize_t w = write(out, buf + o, (size_t)(n - o)); if (w < 0) { r = -1; break; } o += w; }
    if (n < 0) r = -1;
    int e = errno; close(in); if (close(out)) r = -1; errno = e; return r;
}
int clonefile(const char *src, const char *dst, uint32_t flags) {
    struct stat st; if ((flags & CLONE_NOFOLLOW ? lstat : stat)(src, &st)) return -1;
    if (!access(dst, F_OK)) { errno = EEXIST; return -1; }
    if (!S_ISDIR(st.st_mode)) return copy_file(src, dst, st.st_mode);
    if (mkdir(dst, st.st_mode & 07777)) return -1;
    DIR *d = opendir(src); if (!d) return -1;
    struct dirent *e; int r = 0;
    while (!r && (e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char a[PATH_MAX], b[PATH_MAX]; snprintf(a, sizeof a, "%s/%s", src, e->d_name); snprintf(b, sizeof b, "%s/%s", dst, e->d_name);
        r = clonefile(a, b, flags);
    }
    int er = errno; closedir(d); errno = er; return r;
}
int renamex_np(const char *from, const char *to, unsigned flags) {
    unsigned lf = (flags & RENAME_SWAP ? 2u /* RENAME_EXCHANGE */ : 0) | (flags & RENAME_EXCL ? 1u /* RENAME_NOREPLACE */ : 0);
    return (int)syscall(SYS_renameat2, AT_FDCWD, from, AT_FDCWD, to, lf);
}

// ---------------- sysctl: the process start time ----------------
int sysctl(int *name, unsigned namelen, void *old, size_t *oldlen, void *newp, size_t newlen) {
    (void)newp; (void)newlen;
    if (namelen != 4 || name[0] != CTL_KERN || name[1] != KERN_PROC || name[2] != KERN_PROC_PID || !old || !oldlen || *oldlen < sizeof(struct kinfo_proc)) { errno = ENOTSUP; return -1; }
    char b[1024]; int fd = open("/proc/self/stat", O_RDONLY | O_CLOEXEC); if (fd < 0) return -1;
    ssize_t n = read(fd, b, sizeof b - 1); close(fd); if (n <= 0) return -1; b[n] = 0;
    char *p = strrchr(b, ')'); if (!p) return -1;
    unsigned long long start = 0; int field = 2;   // after the command: field 3 is the state; starttime is field 22, in clock ticks since boot
    for (char *t = strtok(p + 1, " "); t; t = strtok(NULL, " ")) if (++field == 22) { start = strtoull(t, NULL, 10); break; }
    struct timespec rt, bt; clock_gettime(CLOCK_REALTIME, &rt); clock_gettime(CLOCK_BOOTTIME, &bt);
    double boot = rt.tv_sec + rt.tv_nsec / 1e9 - (bt.tv_sec + bt.tv_nsec / 1e9), at = boot + (double)start / (double)sysconf(_SC_CLK_TCK);
    struct kinfo_proc *kp = old; memset(kp, 0, sizeof *kp);
    kp->kp_proc.p_starttime.tv_sec = (time_t)at; kp->kp_proc.p_starttime.tv_usec = (suseconds_t)((at - (double)(time_t)at) * 1e6);
    *oldlen = sizeof *kp; return 0;
}
int sysctlbyname(const char *name, void *old, size_t *oldlen, void *newp, size_t newlen) { (void)name; (void)old; (void)oldlen; (void)newp; (void)newlen; errno = ENOENT; return -1; }

// libproc rusage: unavailable on OHOS; the guest-file layer falls back to anonymous memory on failure (hle_svc.c)
int proc_pid_rusage(int pid, int flavor, rusage_info_t *buffer) { (void)pid; (void)flavor; (void)buffer; errno = ENOTSUP; return -1; }

// ---------------- crt_externs: the executable path and argument vector from /proc/self ----------------
int _NSGetExecutablePath(char *buf, uint32_t *size) {
    char tmp[4096]; ssize_t n = readlink("/proc/self/exe", tmp, sizeof tmp - 1);
    if (n < 0) return -1; tmp[n] = 0;
    if ((uint32_t)n + 1 > *size) { *size = (uint32_t)n + 1; return -1; }
    memcpy(buf, tmp, (size_t)n + 1); return 0;
}
static char *g_compat_argv[256]; static int g_compat_argc; static int g_compat_argv_done;
static void compat_argv_init(void) {
    if (g_compat_argv_done) return; g_compat_argv_done = 1;
    int fd = open("/proc/self/cmdline", O_RDONLY | O_CLOEXEC); if (fd < 0) return;
    char b[8192]; ssize_t n = read(fd, b, sizeof b - 1); close(fd); if (n <= 0) return; b[n] = 0;
    for (char *p = b; p < b + n && g_compat_argc < 255; ) { g_compat_argv[g_compat_argc++] = strdup(p); p += strlen(p) + 1; }
}
char ***_NSGetArgv(void) { compat_argv_init(); static char **argvp = g_compat_argv; return &argvp; }
int *_NSGetArgc(void) { compat_argv_init(); return &g_compat_argc; }
