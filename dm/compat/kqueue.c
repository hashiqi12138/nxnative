// kqueue(2) for OHOS, over poll(2). See dm/compat/include/sys/event.h for what is implemented and why.
//
// The kqueue descriptor is a socketpair's read end, so it is a real fd the caller can close and select on. The
// registrations live in a process-wide table keyed by that fd; kevent() looks them up, builds pollfds, waits,
// and fills the caller's event list. One lock guards the table, and it is not held while poll() blocks.

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/socket.h>
#include <unistd.h>

#define MAX_WATCH 64

typedef struct {
    int kq;                       // the kqueue this registration belongs to (0 = free slot)
    struct kevent ev;
    int active;
} watch_t;

static watch_t g_watch[MAX_WATCH];
static pthread_mutex_t g_watch_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_kq_counter = 1;

int kqueue(void) {
    // A socketpair gives a descriptor that behaves like a kqueue's: it can be closed, and poll() on it reports
    // nothing until something is written. Nothing is ever written, so it only serves as a unique handle.
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) return -1;
    close(sv[1]);
    pthread_mutex_lock(&g_watch_mu);
    int kq = sv[0];
    g_kq_counter++;
    pthread_mutex_unlock(&g_watch_mu);
    return kq;
}

static watch_t *find_slot(int kq, uintptr_t ident, short filter) {
    for (int i = 0; i < MAX_WATCH; i++)
        if (g_watch[i].active && g_watch[i].kq == kq && g_watch[i].ev.ident == ident && g_watch[i].ev.filter == filter)
            return &g_watch[i];
    return NULL;
}

static watch_t *free_slot(void) {
    for (int i = 0; i < MAX_WATCH; i++)
        if (!g_watch[i].active) return &g_watch[i];
    return NULL;
}

static int apply_change(const struct kevent *kev, int kq) {
    if (kev->flags & EV_DELETE) {
        watch_t *w = find_slot(kq, kev->ident, kev->filter);
        if (!w) { errno = ENOENT; return -1; }
        w->active = 0;
        return 0;
    }
    if (kev->flags & EV_ADD) {
        watch_t *w = find_slot(kq, kev->ident, kev->filter);
        if (!w) {
            w = free_slot();
            if (!w) { errno = ENOMEM; return -1; }
            w->active = 1;
            w->kq = kq;
            w->ev = *kev;
        } else {
            // Re-adding an existing filter updates it, as kqueue does.
            unsigned short keep = w->ev.flags;
            w->ev = *kev;
            w->ev.flags = (unsigned short)(keep | kev->flags);
        }
        return 0;
    }
    return 0;   // EV_ENABLE / EV_DISABLE / EV_CLEAR alone: nothing to change here (see the header)
}

int kevent(int kq, const struct kevent *changelist, int nchanges,
           struct kevent *eventlist, int nevents, const struct timespec *timeout) {
    pthread_mutex_lock(&g_watch_mu);
    for (int i = 0; i < nchanges; i++) {
        if (apply_change(&changelist[i], kq)) {
            // kqueue reports a failed change by placing it in the event list with EV_ERROR and the errno in
            // data, rather than failing the whole call. Do that when there is room.
            if (eventlist && nevents > 0) {
                eventlist[0] = changelist[i];
                eventlist[0].flags |= EV_ERROR;
                eventlist[0].data = errno;
                pthread_mutex_unlock(&g_watch_mu);
                return 1;
            }
            pthread_mutex_unlock(&g_watch_mu);
            return -1;
        }
    }

    // Snapshot the watches for this kqueue into pollfds. Done under the lock; poll runs outside it.
    struct pollfd pf[MAX_WATCH];
    watch_t *map[MAX_WATCH];
    int n = 0;
    for (int i = 0; i < MAX_WATCH && n < MAX_WATCH; i++) {
        if (!g_watch[i].active || g_watch[i].kq != kq) continue;
        pf[n].fd = (int)g_watch[i].ev.ident;
        // EVFILT_EXCEPT asks for out-of-band data, which poll reports as POLLPRI; a read filter asks for POLLIN.
        pf[n].events = g_watch[i].ev.filter == EVFILT_EXCEPT ? POLLPRI
                     : g_watch[i].ev.filter == EVFILT_READ ? POLLIN : POLLOUT;
        pf[n].revents = 0;
        map[n] = &g_watch[i];
        n++;
    }
    pthread_mutex_unlock(&g_watch_mu);

    int ms = -1;
    if (timeout) ms = (int)(timeout->tv_sec * 1000 + timeout->tv_nsec / 1000000);
    int rc = poll(pf, (nfds_t)n, ms);
    if (rc <= 0) return rc;   // 0 = timeout, -1 = error, both mean what they mean to kqueue

    int out = 0;
    for (int i = 0; i < n && out < nevents; i++) {
        if (!pf[i].revents) continue;
        struct kevent e = map[i]->ev;
        e.flags &= (unsigned short)~EV_EOF;
        if (pf[i].revents & (POLLHUP | POLLERR)) {
            // kqueue sets EV_EOF on the read filter when the peer closed; the caller reads the flag to tell a
            // clean close from a plain wake-up.
            e.flags |= EV_EOF;
        }
        e.data = 1;   // bytes readable is not what the caller uses; it only asks whether the filter fired
        eventlist[out++] = e;
    }
    return out;
}
