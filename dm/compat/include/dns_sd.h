// dns_sd.h (Bonjour) on OHOS: the one query dm/host/hle_net_resolve.c makes.
//
// That caller does a single IPv4 DNSServiceGetAddrInfo for a hostname and reads the addresses back through the
// callback. mDNS is not what it needs - it needs the system resolver with a deadline - so the implementation
// below is getaddrinfo(3) behind Bonjour's shape. Browse, registration, TXT records, service discovery and the
// long-lived query interface are absent: a caller that needs them gets a build error rather than a query that
// silently returns nothing.
//
// The parts kept faithful to Bonjour, because the caller reads them:
//   - the callback runs once per address with kDNSServiceFlagsAdd, and the last one omits
//     kDNSServiceFlagsMoreComing so the caller knows the answer is complete;
//   - a failure is reported through the callback's errorCode, not the return value, once the query has started;
//   - DNSServiceRefDeallocate may run from another thread while the query is in flight.
#ifndef DM_COMPAT_DNS_SD_H
#define DM_COMPAT_DNS_SD_H

#include <netinet/in.h>
#include <stdint.h>

typedef int32_t DNSServiceErrorType;
typedef uint32_t DNSServiceFlags;
typedef struct _DNSServiceRef_t *DNSServiceRef;
typedef uint32_t DNSServiceProtocol;

#define kDNSServiceErr_NoError            0
#define kDNSServiceErr_Unknown           (-65537)
#define kDNSServiceErr_BadParam          (-65540)
#define kDNSServiceErr_BadFlags          (-65541)
#define kDNSServiceErr_Unsupported       (-65544)
#define kDNSServiceErr_NoSuchName        (-65548)
#define kDNSServiceErr_NoMemory          (-65539)
#define kDNSServiceErr_ServiceNotRunning (-65538)
#define kDNSServiceErr_NotPermitted      (-65551)
#define kDNSServiceErr_PolicyDenied      (-65562)
#define kDNSServiceErr_NoSuchRecord      (-65554)
#define kDNSServiceErr_Timeout           (-65568)

#define kDNSServiceFlagsMoreComing 0x1
#define kDNSServiceFlagsAdd        0x2
#define kDNSServiceFlagsTimeout    0x10000

#define kDNSServiceProtocol_IPv4 0x01
#define kDNSServiceProtocol_IPv6 0x02

typedef void (*DNSServiceGetAddrInfoReply)(DNSServiceRef sdRef, DNSServiceFlags flags, uint32_t interfaceIndex,
                                           DNSServiceErrorType errorCode, const char *hostname,
                                           const struct sockaddr *address, uint32_t ttl, void *context);

DNSServiceErrorType DNSServiceGetAddrInfo(DNSServiceRef *sdRef, DNSServiceFlags flags, uint32_t interfaceIndex,
                                          DNSServiceProtocol protocol, const char *hostname,
                                          DNSServiceGetAddrInfoReply callBack, void *context);
// Runs the query on `queue`. This port resolves synchronously inside DNSServiceGetAddrInfo (the caller is
// already on a serial queue and wants the answer before it returns), so the queue is remembered and the
// callback is delivered on the calling thread - which is that queue. Kept because the caller checks its
// result: a NULL queue is a bad parameter, as Bonjour says.
DNSServiceErrorType DNSServiceSetDispatchQueue(DNSServiceRef sdRef, void *queue);
void DNSServiceRefDeallocate(DNSServiceRef sdRef);

#endif
