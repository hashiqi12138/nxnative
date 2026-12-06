// kqueue(2) on OHOS: the one watcher dm/host/hle_net_backend.c uses.
//
// The caller registers one read filter on a socket, waits for it, and asks whether the peer closed. That is
// the whole surface here: kqueue(), EV_SET, and kevent() with a read filter. There is no write filter, no
// timer, no user event, no EVFILT_PROC - a caller that needs one gets a build error rather than a watcher
// that never fires.
//
// The implementation is poll(2): the registration is kept in a small table on the kqueue descriptor and each
// kevent() call turns the table into pollfds. That gives the same answers for the read case, at the cost of
// rebuilding the array on every wait - which is what a 9-call site can afford, and far less code than a
// real event loop.
#ifndef DM_COMPAT_SYS_EVENT_H
#define DM_COMPAT_SYS_EVENT_H

#include <stdint.h>
#include <time.h>

struct kevent {
    uintptr_t ident;      // the socket (fd) being watched
    short filter;         // EVFILT_READ
    unsigned short flags; // EV_ADD, EV_CLEAR, EV_EOF, EV_ERROR
    unsigned int fflags;
    intptr_t data;
    void *udata;
};

#define EVFILT_READ   (-1)
#define EVFILT_WRITE  (-2)
// EVFILT_EXCEPT with NOTE_OOB: "tell me when out-of-band data arrives on this socket". Linux has no kqueue, and
// poll(2) has no OOB flag either - the portable way to notice it is to keep the socket's OOB data inline
// (SO_OOBINLINE) or to poll for POLLPRI. hle_net_backend.c registers this filter and reads NOTE_OOB back from
// fflags; the compat layer maps the filter to POLLPRI (see kqueue.c), so the arrival still ends the wait. The
// filter and note values are Darwin's, kept so the caller's comparisons read the same.
#define EVFILT_EXCEPT (-15)
#define NOTE_OOB      0x00000002

#define EV_ADD     0x0001
#define EV_DELETE  0x0002
#define EV_ENABLE  0x0004
#define EV_DISABLE 0x0008
#define EV_CLEAR   0x0020
#define EV_EOF     0x8000
#define EV_ERROR   0x4000

#define EV_SET(kevp, a, b, c, d, e, f) do {          \
    struct kevent *dm_kq_ = (kevp);                   \
    dm_kq_->ident = (uintptr_t)(a);                   \
    dm_kq_->filter = (short)(b);                      \
    dm_kq_->flags = (unsigned short)(c);              \
    dm_kq_->fflags = (unsigned int)(d);               \
    dm_kq_->data = (intptr_t)(e);                     \
    dm_kq_->udata = (f);                              \
} while (0)

int kqueue(void);
int kevent(int kq, const struct kevent *changelist, int nchanges,
           struct kevent *eventlist, int nevents, const struct timespec *timeout);

#endif
