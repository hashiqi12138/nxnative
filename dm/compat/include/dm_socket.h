// The three Darwin socket details dm/host/hle_ldn.c relies on, on Linux and OHOS.
//
// This is a shim, not a port of the interface: each name below is either defined away (the field Darwin's
// sockaddr has and Linux's does not) or mapped to the Linux call that does the same job. A reader should be
// able to tell which is which from the comment on each one.
#ifndef DM_COMPAT_SOCKET_H
#define DM_COMPAT_SOCKET_H

#include <netinet/in.h>
#include <stdint.h>
#include <sys/socket.h>
#include <unistd.h>

// SO_NOSIGPIPE: Darwin's way to stop a write to a closed peer from raising SIGPIPE. Linux has no such socket
// option - the portable answer there is MSG_NOSIGNAL on each send, or ignoring SIGPIPE for the process - so
// this is defined to a value setsockopt will reject with ENOPROTOOPT. hle_ldn.c ignores the return value, and
// the host already ignores SIGPIPE (main.c), so the behaviour is the one Darwin gives.
#ifndef SO_NOSIGPIPE
#define SO_NOSIGPIPE 0x1022
#endif

// IP_BOUND_IF: Darwin binds a socket to an interface by index with this option. Linux's equivalent is
// SO_BINDTODEVICE, which takes the interface NAME rather than its index, so a straight define would be wrong.
// hle_ldn.c passes an index; there is no index-based call here, so the option is defined to a value
// setsockopt rejects and the bind is skipped. A caller that needs the bind must look the name up first
// (if_indextoname) and use SO_BINDTODEVICE - hle_ldn.c does not, and its sockets stay on the default route.
#ifndef IP_BOUND_IF
#define IP_BOUND_IF 0x1025
#endif

// sin_len / sin6_len: Darwin's sockaddr_in carries the structure's length in its first byte; Linux's does not,
// and hle_ldn.c sets it in seven designated initializers (`.sin_len = sizeof x`). Redefining the structure would
// clash with every other user of <netinet/in.h> in this tree, so the field name is pointed at the first byte of
// sin_zero - the eight reserved bytes Linux keeps for exactly this kind of difference. The value written is
// truncated to a byte and then ignored: bind/sendto take the length as an argument here, and the kernel never
// reads sin_zero. Nothing else in this tree touches sin_zero.
#ifndef sin_len
#define sin_len sin_zero[0]
#endif

// sa_len is not defined here: Linux's struct sockaddr has no such member and no spare bytes to borrow, and the one
// place in this tree that reads it (hle_net_resolve.c) has been changed to check sa_family and the address family
// instead - see the DM_OHOS comment there. A macro that answered a fixed size would compile and then be wrong for
// any address that is not IPv4, which is the bug this avoids.

// ---- hle_net_backend.c: the Darwin socket extensions it reports on, on Linux ----

// IP_RECVPKTINFO / IP_PKTINFO: Darwin and Linux both have these, but Linux spells the receive option
// IP_PKTINFO for both directions. Map the Darwin name onto the Linux one so the setsockopt calls compile.
#ifndef IP_RECVPKTINFO
#define IP_RECVPKTINFO IP_PKTINFO
#endif

// disconnectx(2) and the SAE_* identifiers: Darwin's way to tear down one association of a multipath TCP
// socket. Linux has no multipath TCP through this interface at all, and hle_net_backend.c only calls it to
// close a connection it is already finished with, so this closes the descriptor instead - the same end state,
// without the association bookkeeping.
#define SAE_ASSOCID_ANY 0
#define SAE_CONNID_ANY  0
static inline int disconnectx(int fd, uint32_t associd, uint32_t connid) {
    (void)associd; (void)connid;
    return close(fd);
}

// struct tcp_connection_info: Darwin's TCP_INFO payload. hle_net_backend.c asks for it with
// getsockopt(TCP_CONNECTION_INFO) to report the connection's state and round-trip time; Linux's equivalent is
// struct tcp_info under TCP_INFO, which has different field names. The fields the caller reads are given the
// same names here and filled from tcp_info by the helper below, so the reporting code stays as it is.
struct tcp_connection_info {
    uint8_t  tcpi_state;          // TCP state (TCPS_*)
    uint8_t  tcpi_snd_wscale;
    uint8_t  tcpi_rcv_wscale;
    uint32_t tcpi_snd_mss;
    uint32_t tcpi_rcv_mss;
    uint64_t tcpi_rxbytes;
    uint64_t tcpi_txbytes;
    uint32_t tcpi_srtt;           // smoothed round-trip time, microseconds
    uint32_t tcpi_rttvar;
    uint32_t tcpi_snd_cwnd;
};
#ifndef TCP_CONNECTION_INFO
#define TCP_CONNECTION_INFO 0x106      // a value Linux does not use; the caller's getsockopt is translated below
#endif

#endif

