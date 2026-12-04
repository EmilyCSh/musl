/* Name resolution through the mDNSResponder daemon (mDNS and unicast DNS).
 * The entry points return DNSSD_UNAVAILABLE when the daemon cannot be used,
 * so that the caller falls back to the built-in resolver. */
#include <string.h>
#include <ctype.h>
#include <poll.h>
#include <time.h>
#include <errno.h>
#include <pthread.h>
#include <netinet/in.h>
#include <resolv.h>
#include "dns_sd_embed.h"
#include "../network/lookup.h"

#define RR_A     1
#define RR_CNAME 5
#define RR_AAAA  28
#define RR_OPT   41
#define CLASS_IN 1

/* Once a query has answered, the others get at most twice the time taken so
 * far plus this: over mDNS a missing AAAA record is often never denied. */
#define GRACE_MS 1000

/* mDNS responders delay answers to shared records (e.g. PTR) by up to 120 ms
 * and each host answers on its own: collect until the network is quiet. */
#define MDNS_QUIET_MS 250

/* A wire-format name in text form, with every byte escaped as \DDD. */
#define TEXT_NAME_MAX 1024

enum { PENDING, ANSWERED, NO_ANSWER };

struct record {
	const char *name;
	int type, class, len;
	const unsigned char *data;
	unsigned ttl, ifindex;
};

struct lookup;

struct query {
	DNSServiceRef ref;
	int type, state;
	struct lookup *lookup;
};

struct lookup {
	struct query queries[2];
	int nqueries;
	int replied;	/* the daemon reported at least one result */
	int definite;	/* ...that was not just its own timeout */
	int more;	/* the daemon has more results queued */
	int collect_all;	/* wait for every mDNS responder, not just the first */
	int multicast;	/* some result came from mDNS */
	unsigned long last_result;
	void (*add)(struct lookup *, struct query *, const struct record *);

	/* __dnssd_lookup_name */
	struct address *addrs;
	char *canon;
	int naddrs;

	/* __dnssd_res_send */
	unsigned char *pkt;
	int pktlen, pktsize, anstart, ancount, truncated;
};

static unsigned long now_ms(void)
{
	struct timespec ts;
	if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0 && errno == ENOSYS)
		clock_gettime(CLOCK_REALTIME, &ts);
	return (unsigned long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void on_result(DNSServiceRef ref, DNSServiceFlags flags,
	uint32_t ifindex, DNSServiceErrorType err, const char *name,
	uint16_t type, uint16_t class, uint16_t len, const void *data,
	uint32_t ttl, void *ctx)
{
	struct query *q = ctx;
	struct lookup *l = q->lookup;

	l->replied = 1;
	l->more = flags & kDNSServiceFlagsMoreComing;
	if (err != kDNSServiceErr_NoError) {
		/* A negative answer (the daemon does not tell NXDOMAIN from
		 * NODATA), or the daemon giving up on the name. */
		if (err != kDNSServiceErr_Timeout) l->definite = 1;
		if (q->state == PENDING) q->state = NO_ANSWER;
		return;
	}
	if (!(flags & kDNSServiceFlagsAdd)) return;
	l->definite = 1;
	l->last_result = now_ms();
	/* Unicast DNS results carry no interface. */
	if (ifindex) l->multicast = 1;
	if (type == q->type) q->state = ANSWERED;
	l->add(l, q, &(struct record){
		.name = name, .type = type, .class = class, .len = len,
		.data = data, .ttl = ttl, .ifindex = ifindex });
}

static int count_queries(const struct lookup *l, int state)
{
	int i, n = 0;
	for (i=0; i<l->nqueries; i++)
		n += l->queries[i].state == state;
	return n;
}

static int start_queries(struct lookup *l, DNSServiceRef conn, const char *name, int class)
{
	const DNSServiceFlags flags = kDNSServiceFlagsShareConnection
		| kDNSServiceFlagsReturnIntermediates	/* CNAMEs, negative answers */
		| kDNSServiceFlagsTimeout;		/* daemon gives up on silent names */
	int i;

	for (i=0; i<l->nqueries; i++) {
		struct query *q = &l->queries[i];
		q->lookup = l;
		q->ref = conn;
		if (DNSServiceQueryRecord(&q->ref, flags, 0, name, q->type,
		    class, on_result, q) != kDNSServiceErr_NoError)
			return -1;
	}
	return 0;
}

static void wait_for_answers(struct lookup *l, DNSServiceRef conn, unsigned long timeout, int cs)
{
	struct pollfd pfd = { .fd = DNSServiceRefSockFD(conn), .events = POLLIN };
	unsigned long start = now_ms(), now, deadline = start + timeout, until;
	int shortened = 0, r;

	for (now = start; now < deadline; now = now_ms()) {
		until = deadline;
		if (!count_queries(l, PENDING) && !l->more) {
			if (!l->collect_all || !l->multicast) return;
			if (until > l->last_result + MDNS_QUIET_MS)
				until = l->last_result + MDNS_QUIET_MS;
			if (now >= until) return;
		} else if (!shortened && count_queries(l, ANSWERED)) {
			unsigned long grace = 2*(now - start) + GRACE_MS;
			if (deadline - now > grace) deadline = until = now + grace;
			shortened = 1;
		}
		pthread_setcancelstate(cs, 0);
		r = poll(&pfd, 1, until - now);
		pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, 0);
		if (r < 0 && errno != EINTR) return;
		if (r > 0 && DNSServiceProcessResult(conn) != kDNSServiceErr_NoError) return;
	}
}

static void close_connection(void *conn)
{
	DNSServiceRefDeallocate(conn);
}

/* Returns DNSSD_UNAVAILABLE unless the daemon reported at least one result. */
static int run_lookup(struct lookup *l, const char *name, int class, unsigned timeout_s)
{
	DNSServiceRef conn;
	int cs, ret = DNSSD_UNAVAILABLE;

	pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cs);
	if (DNSServiceCreateConnection(&conn) == kDNSServiceErr_NoError) {
		pthread_cleanup_push(close_connection, conn);
		if (start_queries(l, conn, name, class) == 0) {
			wait_for_answers(l, conn, 1000UL*timeout_s, cs);
			if (l->replied) ret = 0;
		}
		pthread_cleanup_pop(1);
	}
	pthread_setcancelstate(cs, 0);
	return ret;
}

/* Append the root label so that the daemon does not apply a search list of
 * its own; the caller already handles search domains. */
static int make_absolute(char out[static 256], const char *name)
{
	size_t l = strnlen(name, 255);
	if (!l || l > 253 + (name[l-1]=='.')) return -1;
	memcpy(out, name, l);
	if (out[l-1] != '.') out[l++] = '.';
	out[l] = 0;
	return 0;
}

static int is_valid_hostname(const char *host)
{
	const unsigned char *s;
	if (strnlen(host, 255)-1 >= 254) return 0;
	for (s=(void *)host; *s>=0x80 || *s=='.' || *s=='-' || isalnum(*s); s++);
	return !*s;
}

static int has_address(const struct lookup *l, const struct address *a)
{
	int i;
	for (i=0; i<l->naddrs; i++)
		if (l->addrs[i].family == a->family && l->addrs[i].scopeid == a->scopeid
		    && !memcmp(l->addrs[i].addr, a->addr, sizeof a->addr))
			return 1;
	return 0;
}

static void add_address(struct lookup *l, struct query *q, const struct record *rr)
{
	struct address a = { 0 };
	char target[256];

	if (rr->type == RR_CNAME) {
		/* The daemon reports names in rdata uncompressed. */
		if (__dn_expand(rr->data, rr->data + rr->len, rr->data,
		    target, sizeof target) > 0 && is_valid_hostname(target))
			strcpy(l->canon, target);
		return;
	}
	if (rr->type == RR_A && rr->len == 4) a.family = AF_INET;
	else if (rr->type == RR_AAAA && rr->len == 16) a.family = AF_INET6;
	else return;
	memcpy(a.addr, rr->data, rr->len);

	/* Link-local addresses (common over mDNS) only work on the
	 * interface they were seen on. */
	if (a.family == AF_INET6 && IN6_IS_ADDR_LINKLOCAL((struct in6_addr *)a.addr))
		a.scopeid = rr->ifindex;

	/* mDNS reports the same address once per interface. */
	if (l->naddrs < MAXADDRS && !has_address(l, &a))
		l->addrs[l->naddrs++] = a;
}

int __dnssd_lookup_name(struct address buf[static MAXADDRS], char canon[static 256], const char *name, int family, const struct resolvconf *conf)
{
	struct lookup l = { .add = add_address, .addrs = buf, .canon = canon };
	char fqdn[256];

	if (make_absolute(fqdn, name) < 0) return 0;
	if (family != AF_INET6) l.queries[l.nqueries++].type = RR_A;
	if (family != AF_INET) l.queries[l.nqueries++].type = RR_AAAA;

	/* One second more than the resolver timeout, so that with the defaults
	 * the daemon's own 5 s multicast timeout ends .local lookups first. */
	if (run_lookup(&l, fqdn, CLASS_IN, conf->timeout + 1) < 0)
		return DNSSD_UNAVAILABLE;
	return l.naddrs;
}

/* Convert a name as reported by the daemon (text, with \. and \DDD escapes)
 * to uncompressed wire format. */
static int name_to_wire(unsigned char out[static 255], const char *s)
{
	int n = 1, len = 0, lenpos = 0, c;

	out[0] = 0;
	if (!strcmp(s, ".")) return 1;
	while ((c = (unsigned char)*s++)) {
		if (c == '.') {
			if (!len || n >= 255) return -1;
			out[lenpos] = len;
			lenpos = n++;
			out[lenpos] = len = 0;
			continue;
		}
		if (c == '\\') {
			if (isdigit(s[0]) && isdigit(s[1]) && isdigit(s[2])) {
				c = (s[0]-'0')*100 + (s[1]-'0')*10 + (s[2]-'0');
				if (c > 255) return -1;
				s += 3;
			} else if (*s) {
				c = (unsigned char)*s++;
			} else {
				return -1;
			}
		}
		if (len == 63 || n >= 254) return -1;
		out[n++] = c;
		len++;
	}
	if (len) {
		out[lenpos] = len;
		out[n++] = 0;
	}
	return n;
}

static void put16(unsigned char *p, unsigned v)
{
	p[0] = v >> 8;
	p[1] = v;
}

static void put32(unsigned char *p, unsigned v)
{
	put16(p, v >> 16);
	put16(p+2, v);
}

/* Whether the uncompressed record rr (of length len) is already among the
 * answers, ignoring the TTL. */
static int has_answer(const struct lookup *l, const unsigned char *rr, int len)
{
	const unsigned char *p = l->pkt + l->anstart;
	int i, n, size;

	for (i=0; i<l->ancount; i++, p += size) {
		for (n=0; p[n]; n += p[n]+1);
		n++;
		size = n + 10 + p[n+8]*256 + p[n+9];
		if (size == len && !memcmp(p, rr, n+4) && !memcmp(p+n+8, rr+n+8, len-n-8))
			return 1;
	}
	return 0;
}

static void add_answer(struct lookup *l, struct query *q, const struct record *rr)
{
	unsigned char owner[255], *p;
	int n, len;

	if (l->truncated || (n = name_to_wire(owner, rr->name)) < 0) return;
	len = n + 10 + rr->len;
	if (l->pktlen + len > l->pktsize) {
		l->truncated = 1;
		return;
	}
	p = l->pkt + l->pktlen;
	memcpy(p, owner, n);
	put16(p+n, rr->type);
	put16(p+n+2, rr->class);
	put32(p+n+4, rr->ttl);
	put16(p+n+8, rr->len);
	memcpy(p+n+10, rr->data, rr->len);
	/* mDNS reports the same record once per interface. */
	if (has_answer(l, p, len)) return;
	l->pktlen += len;
	l->ancount++;
}

/* Convert the uncompressed wire-format name at p to the daemon's absolute text
 * form. Dots and backslashes inside labels (common in DNS-SD instance names)
 * must be escaped, unlike in dn_expand() output. Returns the wire length. */
static int wire_to_text(char out[static TEXT_NAME_MAX], const unsigned char *p, const unsigned char *end)
{
	const unsigned char *start = p;
	int n, c;

	while (p < end && *p) {
		/* Lengths over 63 include compression pointers. */
		if ((n = *p++) > 63 || n >= end - p || p + n - start >= 255) return -1;
		while (n--) {
			c = *p++;
			if (c == '.' || c == '\\') {
				*out++ = '\\';
				*out++ = c;
			} else if (c < 0x20 || c == 0x7f) {
				*out++ = '\\';
				*out++ = '0' + c/100;
				*out++ = '0' + c/10%10;
				*out++ = '0' + c%10;
			} else {
				*out++ = c;
			}
		}
		*out++ = '.';
	}
	if (p >= end) return -1;
	if (p == start) *out++ = '.';
	*out = 0;
	return p + 1 - start;
}

/* Accept only a standard query with one question and no other records
 * (in particular no EDNS). Returns the length of header plus question. */
static int parse_query(const unsigned char *msg, int len, char name[static TEXT_NAME_MAX], int *type, int *class)
{
	int n;

	if (len < 12 || (msg[2] & 0xf8)
	    || msg[4] || msg[5] != 1 || msg[6] || msg[7]
	    || msg[8] || msg[9] || msg[10] || msg[11])
		return -1;
	n = wire_to_text(name, msg+12, msg+len);
	if (n < 0 || 12+n+4 > len) return -1;
	*type = msg[12+n]*256 + msg[12+n+1];
	*class = msg[12+n+2]*256 + msg[12+n+3];
	return 12+n+4;
}

int __dnssd_res_send(const unsigned char *msg, int msglen, unsigned char *answer, int anslen)
{
	struct lookup l = { .nqueries = 1, .collect_all = 1, .add = add_answer, .pkt = answer, .pktsize = anslen };
	struct resolvconf conf;
	char name[TEXT_NAME_MAX];
	int type, class, qlen;

	qlen = parse_query(msg, msglen, name, &type, &class);
	if (qlen < 0 || qlen > anslen) return DNSSD_UNAVAILABLE;
	/* Zone transfers, ANY and other classes need a real server. */
	if (class != CLASS_IN || type == RR_OPT || (type >= 251 && type <= 255))
		return DNSSD_UNAVAILABLE;
	if (__get_resolv_conf(&conf, 0, 0) < 0) return DNSSD_UNAVAILABLE;

	/* The reply starts as a copy of the query's header and question. */
	memcpy(answer, msg, qlen);
	l.pktlen = l.anstart = qlen;
	l.queries[0].type = type;
	if (run_lookup(&l, name, class, conf.timeout + 1) < 0)
		return DNSSD_UNAVAILABLE;
	/* The daemon timed out: no reply, as the built-in resolver reports. */
	if (!l.definite) return -1;

	answer[2] = 0x80 | (msg[2] & 1) | (l.truncated ? 2 : 0);	/* QR, RD, TC */
	answer[3] = 0x80;	/* RA; RCODE 0 since NXDOMAIN cannot be told apart */
	put16(answer+6, l.ancount);
	return l.pktlen;
}
