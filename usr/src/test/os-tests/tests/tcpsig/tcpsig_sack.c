/*
 * This file and its contents are supplied under the terms of the
 * Common Development and Distribution License ("CDDL"), version 1.0.
 * You may only use this file in accordance with the terms of version
 * 1.0 of the CDDL.
 *
 * A full copy of the text of the CDDL should have accompanied this
 * source.  A copy of the CDDL is also available via the Internet at
 * http://www.illumos.org/license/CDDL.
 */

/*
 * Copyright 2026 Oxide Computer Company
 */

/*
 * Check that a TCP_MD5SIG connection which has negotiated both timestamps
 * and SACK still acknowledges out-of-order data. The timestamp, MD5 and SACK
 * options do not all fit in the 40 bytes of space for TCP options, so the
 * receiver has to omit the SACK blocks rather than fail to send the
 * acknowledgement.
 *
 * Over loopback there is no packet loss, so the test watches lo0 to learn
 * the sequence numbers and timestamps of the connection, and then uses a raw
 * socket to inject a signed segment that leaves a gap in the data.
 */

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <kstat.h>
#include <libdlpi.h>
#include <md5.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/dlpi.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <netinet/in.h>
#include <netinet/in_systm.h>
#include <netinet/ip.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>

#define	PORT_SACK	24139
#define	AUTHSTR		"I want a biscuit, yes, twice cooked!"

#define	FIRST_LEN	100	/* Data sent before the gap */
#define	GAP_LEN		1000	/* Size of the gap */
#define	OOO_LEN		100	/* Data injected after the gap */
#define	DATA_LEN	(FIRST_LEN + GAP_LEN + OOO_LEN)

#define	TCPOPT_LEN_TS	12	/* NOP, NOP, timestamp */
#define	TCPOPT_LEN_SIG	20	/* NOP, NOP, MD5 signature */
#define	CAPTURE_MS	2000

typedef struct {
	uint16_t	seg_sport;
	uint16_t	seg_dport;
	uint32_t	seg_seq;
	uint32_t	seg_ack;
	uint16_t	seg_win;
	uint8_t		seg_flags;
	size_t		seg_datalen;
	bool		seg_ts;
	uint32_t	seg_tsval;
	uint32_t	seg_tsecr;
	bool		seg_sig;
	uint_t		seg_nsack;
} seg_t;

static uint8_t data[DATA_LEN];

static uint16_t
cksum(const void *buf, size_t len, uint32_t sum)
{
	const uint8_t *p = buf;

	for (; len > 1; p += 2, len -= 2)
		sum += (p[0] << 8) | p[1];
	if (len == 1)
		sum += p[0] << 8;
	while (sum >> 16 != 0)
		sum = (sum & 0xffff) + (sum >> 16);
	return ((uint16_t)~sum);
}

static void
parse_options(const uint8_t *opt, size_t len, seg_t *seg)
{
	while (len > 0) {
		uint8_t kind = opt[0], olen;

		if (kind == TCPOPT_EOL)
			break;
		if (kind == TCPOPT_NOP) {
			opt++;
			len--;
			continue;
		}
		if (len < 2 || (olen = opt[1]) < 2 || olen > len)
			break;
		switch (kind) {
		case TCPOPT_TSTAMP:
			if (olen == 10) {
				seg->seg_ts = true;
				(void) memcpy(&seg->seg_tsval, opt + 2, 4);
				(void) memcpy(&seg->seg_tsecr, opt + 6, 4);
				seg->seg_tsval = ntohl(seg->seg_tsval);
				seg->seg_tsecr = ntohl(seg->seg_tsecr);
			}
			break;
		case TCPOPT_MD5:
			seg->seg_sig = true;
			break;
		case TCPOPT_SACK:
			seg->seg_nsack = (olen - 2) / 8;
			break;
		}
		opt += olen;
		len -= olen;
	}
}

/*
 * Wait for a TCP segment on lo0 which matches the ports and, if `ack' is
 * non-zero, acknowledges that sequence number.
 */
static bool
capture(dlpi_handle_t dh, uint16_t sport, uint16_t dport, uint32_t ack,
    size_t datalen, seg_t *seg)
{
	uint8_t buf[65536];

	for (;;) {
		size_t len = sizeof (buf);
		const struct ip *ip;
		const struct tcphdr *th;
		size_t iphl, thl;
		int ret;

		ret = dlpi_recv(dh, NULL, NULL, buf, &len, CAPTURE_MS, NULL);
		if (ret == DL_SYSERR && errno == EINTR)
			continue;
		if (ret == DLPI_ETIMEDOUT)
			return (false);
		if (ret != DLPI_SUCCESS) {
			errx(EXIT_FAILURE, "INTERNAL TEST FAILURE: "
			    "dlpi_recv: %s", dlpi_strerror(ret));
		}

		if (len < sizeof (dl_ipnetinfo_t) + sizeof (struct ip))
			continue;
		ip = (const struct ip *)(buf + sizeof (dl_ipnetinfo_t));
		len -= sizeof (dl_ipnetinfo_t);
		iphl = ip->ip_hl << 2;
		if (ip->ip_v != IPVERSION || ip->ip_p != IPPROTO_TCP ||
		    len < iphl + sizeof (struct tcphdr)) {
			continue;
		}
		th = (const struct tcphdr *)((const uint8_t *)ip + iphl);
		thl = th->th_off << 2;
		if (len < iphl + thl || ntohs(th->th_sport) != sport ||
		    ntohs(th->th_dport) != dport) {
			continue;
		}

		(void) memset(seg, 0, sizeof (*seg));
		seg->seg_sport = sport;
		seg->seg_dport = dport;
		seg->seg_seq = ntohl(th->th_seq);
		seg->seg_ack = ntohl(th->th_ack);
		seg->seg_win = ntohs(th->th_win);
		seg->seg_flags = th->th_flags;
		seg->seg_datalen = ntohs(ip->ip_len) - iphl - thl;
		parse_options((const uint8_t *)th + sizeof (struct tcphdr),
		    thl - sizeof (struct tcphdr), seg);

		if (ack != 0 && seg->seg_ack != ack)
			continue;
		if (seg->seg_datalen != datalen)
			continue;
		return (true);
	}
}

/*
 * Build and send a data segment from the client to the listener, signed as
 * described in RFC 2385.
 */
static void
inject(const seg_t *last, uint32_t seq, const uint8_t *payload, size_t plen)
{
	const size_t thl = sizeof (struct tcphdr) + TCPOPT_LEN_TS +
	    TCPOPT_LEN_SIG;
	uint8_t pkt[sizeof (struct ip) + thl + OOO_LEN];
	struct ip *ip = (struct ip *)pkt;
	struct tcphdr *th = (struct tcphdr *)(pkt + sizeof (struct ip));
	uint8_t *opt = (uint8_t *)th + sizeof (struct tcphdr);
	struct sockaddr_in sin;
	uint8_t pseudo[12];
	uint32_t val;
	MD5_CTX md5;
	int fd, on = 1;

	(void) memset(pkt, 0, sizeof (pkt));
	(void) memcpy(pkt + sizeof (struct ip) + thl, payload, plen);

	ip->ip_v = IPVERSION;
	ip->ip_hl = sizeof (struct ip) >> 2;
	ip->ip_len = htons(sizeof (pkt));
	ip->ip_ttl = 64;
	ip->ip_p = IPPROTO_TCP;
	ip->ip_src.s_addr = htonl(INADDR_LOOPBACK);
	ip->ip_dst.s_addr = htonl(INADDR_LOOPBACK);
	ip->ip_sum = htons(cksum(ip, sizeof (struct ip), 0));

	th->th_sport = htons(last->seg_sport);
	th->th_dport = htons(last->seg_dport);
	th->th_seq = htonl(seq);
	th->th_ack = htonl(last->seg_ack);
	th->th_off = thl >> 2;
	th->th_flags = TH_ACK | TH_PUSH;
	th->th_win = htons(last->seg_win);

	opt[0] = opt[1] = TCPOPT_NOP;
	opt[2] = TCPOPT_TSTAMP;
	opt[3] = 10;
	val = htonl(last->seg_tsval);
	(void) memcpy(opt + 4, &val, 4);
	val = htonl(last->seg_tsecr);
	(void) memcpy(opt + 8, &val, 4);
	opt += TCPOPT_LEN_TS;
	opt[0] = opt[1] = TCPOPT_NOP;
	opt[2] = TCPOPT_MD5;
	opt[3] = 18;

	(void) memcpy(pseudo, &ip->ip_src, 4);
	(void) memcpy(pseudo + 4, &ip->ip_dst, 4);
	pseudo[8] = 0;
	pseudo[9] = IPPROTO_TCP;
	pseudo[10] = (thl + plen) >> 8;
	pseudo[11] = (thl + plen) & 0xff;

	/* Pseudo-header, base TCP header with zero checksum, data, key */
	MD5Init(&md5);
	MD5Update(&md5, pseudo, sizeof (pseudo));
	MD5Update(&md5, th, sizeof (struct tcphdr));
	MD5Update(&md5, payload, plen);
	MD5Update(&md5, AUTHSTR, strlen(AUTHSTR));
	MD5Final(opt + 4, &md5);

	val = 0;
	for (size_t i = 0; i < sizeof (pseudo); i += 2)
		val += (pseudo[i] << 8) | pseudo[i + 1];
	th->th_sum = htons(cksum(th, thl + plen, val));

	if ((fd = socket(PF_INET, SOCK_RAW, IPPROTO_TCP)) == -1)
		err(EXIT_FAILURE, "INTERNAL TEST FAILURE: raw socket");
	if (setsockopt(fd, IPPROTO_IP, IP_HDRINCL, &on, sizeof (on)) != 0)
		err(EXIT_FAILURE, "INTERNAL TEST FAILURE: IP_HDRINCL");

	(void) memset(&sin, 0, sizeof (sin));
	sin.sin_family = AF_INET;
	sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (sendto(fd, pkt, sizeof (pkt), 0, (struct sockaddr *)&sin,
	    sizeof (sin)) != (ssize_t)sizeof (pkt)) {
		err(EXIT_FAILURE, "INTERNAL TEST FAILURE: send injected "
		    "segment");
	}
	(void) close(fd);
}

static uint64_t
sig_stat(const char *name)
{
	kstat_ctl_t *kc;
	kstat_t *ksp;
	kstat_named_t *kn;
	uint64_t val;

	if ((kc = kstat_open()) == NULL)
		err(EXIT_FAILURE, "INTERNAL TEST FAILURE: kstat_open");
	if ((ksp = kstat_lookup(kc, "tcp", 0, "tcpstat")) == NULL ||
	    kstat_read(kc, ksp, NULL) == -1 ||
	    (kn = kstat_data_lookup(ksp, (char *)name)) == NULL) {
		err(EXIT_FAILURE, "INTERNAL TEST FAILURE: read "
		    "tcp:0:tcpstat:%s", name);
	}
	val = kn->value.ui64;
	(void) kstat_close(kc);
	return (val);
}

static int
tcp_socket(void)
{
	int fd, on = 1, bufsz = 1024 * 1024;

	if ((fd = socket(PF_INET, SOCK_STREAM, 0)) == -1)
		err(EXIT_FAILURE, "INTERNAL TEST FAILURE: socket");
	/* A large receive buffer gets window scaling, and with it timestamps */
	if (setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &bufsz, sizeof (bufsz)) != 0)
		err(EXIT_FAILURE, "INTERNAL TEST FAILURE: SO_RCVBUF");
	if (setsockopt(fd, IPPROTO_TCP, TCP_MD5SIG, &on, sizeof (on)) != 0)
		err(EXIT_FAILURE, "INTERNAL TEST FAILURE: TCP_MD5SIG");
	return (fd);
}

static void
read_all(int fd, uint8_t *buf, size_t len)
{
	while (len > 0) {
		ssize_t n = read(fd, buf, len);

		if (n <= 0)
			err(EXIT_FAILURE, "TEST FAILED: read from connection");
		buf += n;
		len -= n;
	}
}

int
main(void)
{
	struct sockaddr_in sin;
	socklen_t slen = sizeof (sin);
	dlpi_handle_t dh;
	int lfd, cfd, sfd, ret;
	uint16_t cport;
	uint64_t nospace;
	uint8_t rbuf[DATA_LEN];
	seg_t last, ackseg;
	uint32_t base;

	arc4random_buf(data, sizeof (data));

	ret = dlpi_open("lo0", &dh, DLPI_RAW | DLPI_PASSIVE | DLPI_IPNETINFO);
	if (ret != DLPI_SUCCESS) {
		errx(EXIT_FAILURE, "INTERNAL TEST FAILURE: open lo0: %s",
		    dlpi_strerror(ret));
	}
	if ((ret = dlpi_bind(dh, DLPI_ANY_SAP, NULL)) != DLPI_SUCCESS ||
	    (ret = dlpi_promiscon(dh, DL_PROMISC_SAP)) != DLPI_SUCCESS) {
		errx(EXIT_FAILURE, "INTERNAL TEST FAILURE: lo0 capture: %s",
		    dlpi_strerror(ret));
	}

	lfd = tcp_socket();
	cfd = tcp_socket();

	(void) memset(&sin, 0, sizeof (sin));
	sin.sin_family = AF_INET;
	sin.sin_port = htons(PORT_SACK);
	sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (bind(lfd, (struct sockaddr *)&sin, sizeof (sin)) != 0 ||
	    listen(lfd, 1) != 0) {
		err(EXIT_FAILURE, "INTERNAL TEST FAILURE: listen");
	}
	if (connect(cfd, (struct sockaddr *)&sin, sizeof (sin)) != 0)
		err(EXIT_FAILURE, "TEST FAILED: connect");
	if ((sfd = accept(lfd, NULL, NULL)) == -1)
		err(EXIT_FAILURE, "TEST FAILED: accept");
	if (getsockname(cfd, (struct sockaddr *)&sin, &slen) != 0)
		err(EXIT_FAILURE, "INTERNAL TEST FAILURE: getsockname");
	cport = ntohs(sin.sin_port);

	/* Send the data before the gap, and note the client's state */
	if (write(cfd, data, FIRST_LEN) != FIRST_LEN)
		err(EXIT_FAILURE, "TEST FAILED: write");
	if (!capture(dh, cport, PORT_SACK, 0, FIRST_LEN, &last)) {
		errx(EXIT_FAILURE, "INTERNAL TEST FAILURE: did not see "
		    "client data on lo0");
	}
	if (!last.seg_ts || !last.seg_sig) {
		errx(EXIT_FAILURE, "INTERNAL TEST FAILURE: connection does "
		    "not have both timestamps (%d) and MD5 (%d)", last.seg_ts,
		    last.seg_sig);
	}
	read_all(sfd, rbuf, FIRST_LEN);
	base = last.seg_seq + FIRST_LEN;
	if (!capture(dh, PORT_SACK, cport, base, 0, &ackseg)) {
		errx(EXIT_FAILURE, "INTERNAL TEST FAILURE: did not see "
		    "acknowledgement of client data on lo0");
	}

	/* Inject the data that follows the gap */
	nospace = sig_stat("tcp_sig_no_space");
	inject(&last, base + GAP_LEN, data + FIRST_LEN + GAP_LEN, OOO_LEN);

	if (!capture(dh, PORT_SACK, cport, base, 0, &ackseg)) {
		(void) printf("TEST FAILED: no acknowledgement of "
		    "out-of-order data (tcp_sig_no_space +%" PRIu64 ")\n",
		    sig_stat("tcp_sig_no_space") - nospace);
		return (EXIT_FAILURE);
	}
	if (!ackseg.seg_sig) {
		(void) printf("TEST FAILED: acknowledgement is not signed\n");
		return (EXIT_FAILURE);
	}
	(void) printf("TEST PASSED: out-of-order data acknowledged with MD5 "
	    "signature, timestamp (%d) and %u SACK blocks\n", ackseg.seg_ts,
	    ackseg.seg_nsack);

	/* Fill the gap, and check that the receiver has the right data */
	if (write(cfd, data + FIRST_LEN, GAP_LEN + OOO_LEN) !=
	    GAP_LEN + OOO_LEN) {
		err(EXIT_FAILURE, "TEST FAILED: write");
	}
	read_all(sfd, rbuf + FIRST_LEN, GAP_LEN + OOO_LEN);
	if (memcmp(rbuf, data, DATA_LEN) != 0) {
		(void) printf("TEST FAILED: received data does not match\n");
		return (EXIT_FAILURE);
	}
	(void) printf("TEST PASSED: received data matches\n");

	(void) close(sfd);
	(void) close(cfd);
	(void) close(lfd);
	dlpi_close(dh);
	return (EXIT_SUCCESS);
}
