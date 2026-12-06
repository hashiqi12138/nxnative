// dns_sd.h for OHOS, over getaddrinfo(3). See dm/compat/include/dns_sd.h for the surface and the reasoning.
//
// One query at a time per DNSServiceRef, answered before DNSServiceGetAddrInfo returns: the caller is already
// running on a serial dispatch queue and expects to finish the job in that turn. That makes the cancellable
// interface a formality here - the query cannot be cancelled because it is already done - which the header
// states rather than hides.

#include <dns_sd.h>
#include <netdb.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

struct _DNSServiceRef_t {
    void *queue;              // remembered from DNSServiceSetDispatchQueue; the caller's own queue
    DNSServiceGetAddrInfoReply reply;
    void *context;
    const char *hostname;     // borrowed for the duration of the call
};

static DNSServiceErrorType map_gai(int rc) {
    switch (rc) {
        case 0: return kDNSServiceErr_NoError;
        case EAI_NONAME: return kDNSServiceErr_NoSuchName;
        case EAI_AGAIN: return kDNSServiceErr_Timeout;      // a resolver that did not answer in time
        case EAI_MEMORY: return kDNSServiceErr_NoMemory;
        case EAI_FAIL: return kDNSServiceErr_NoSuchRecord;
        case EAI_SYSTEM: return kDNSServiceErr_ServiceNotRunning;
        default: return kDNSServiceErr_Unknown;
    }
}

DNSServiceErrorType DNSServiceGetAddrInfo(DNSServiceRef *sdRef, DNSServiceFlags flags, uint32_t interfaceIndex,
                                          DNSServiceProtocol protocol, const char *hostname,
                                          DNSServiceGetAddrInfoReply callBack, void *context) {
    if (!sdRef || !hostname || !callBack) return kDNSServiceErr_BadParam;
    if (!(protocol & kDNSServiceProtocol_IPv4)) return kDNSServiceErr_BadFlags;   // the caller asks for IPv4 only

    DNSServiceRef ref = calloc(1, sizeof *ref);
    if (!ref) return kDNSServiceErr_NoMemory;
    ref->reply = callBack;
    ref->context = context;
    ref->hostname = hostname;

    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;          // the caller's protocol
    hints.ai_socktype = SOCK_DGRAM;     // a name lookup, not a connectable stream
    int rc = getaddrinfo(hostname, NULL, &hints, &res);

    if (rc || !res) {
        // Bonjour reports a failed query through the callback, not the return value, once the ref exists.
        *sdRef = ref;
        callBack(ref, 0, interfaceIndex, map_gai(rc), hostname, NULL, 0, context);
        return kDNSServiceErr_NoError;
    }

    // One callback per address, kDNSServiceFlagsMoreComing on all but the last: that is how the caller knows
    // the answer is complete (hle_net_resolve.c finishes the job when the flag is absent).
    int total = 0;
    for (struct addrinfo *a = res; a; a = a->ai_next) if (a->ai_family == AF_INET) total++;
    int seen = 0;
    *sdRef = ref;
    for (struct addrinfo *a = res; a; a = a->ai_next) {
        if (a->ai_family != AF_INET) continue;
        seen++;
        DNSServiceFlags f = kDNSServiceFlagsAdd;
        if (seen < total) f |= kDNSServiceFlagsMoreComing;
        // ttl 0: getaddrinfo does not report one, and the caller does not read it.
        callBack(ref, f, interfaceIndex, kDNSServiceErr_NoError, hostname, a->ai_addr, 0, context);
    }
    freeaddrinfo(res);
    if (!total) {
        // Resolved but produced no IPv4 address: the same "nothing there" answer Bonjour gives.
        callBack(ref, 0, interfaceIndex, kDNSServiceErr_NoSuchRecord, hostname, NULL, 0, context);
    }
    return kDNSServiceErr_NoError;
}

DNSServiceErrorType DNSServiceSetDispatchQueue(DNSServiceRef sdRef, void *queue) {
    if (!sdRef) return kDNSServiceErr_BadParam;
    if (!queue) return kDNSServiceErr_BadParam;
    sdRef->queue = queue;
    return kDNSServiceErr_NoError;
}

void DNSServiceRefDeallocate(DNSServiceRef sdRef) {
    // Safe after the query has already answered, and safe from another thread: nothing is in flight, because
    // DNSServiceGetAddrInfo finishes before it returns.
    free(sdRef);
}
