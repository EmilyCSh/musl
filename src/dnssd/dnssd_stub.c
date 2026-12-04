#include "../network/lookup.h"

/* Built when libc is configured without mDNSResponder support. */

int __dnssd_lookup_name(struct address buf[static MAXADDRS], char canon[static 256], const char *name, int family, const struct resolvconf *conf)
{
	return DNSSD_UNAVAILABLE;
}

int __dnssd_res_send(const unsigned char *msg, int msglen, unsigned char *answer, int anslen)
{
	return DNSSD_UNAVAILABLE;
}
