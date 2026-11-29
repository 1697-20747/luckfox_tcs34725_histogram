/* luckfox-mdns: answer NAME.local (default luckfox.local) by multicast DNS.
 *
 * A minimal mDNS responder (RFC 6762) so a laptop can reach the board by name
 * with nothing installed: macOS, Windows 10/11 and desktop Linux (Avahi)
 * resolve .local names this way. It answers A queries for NAME.local with the
 * IPv4 address of the interface the query came in on (172.32.0.70 over USB,
 * the Wi-Fi or Ethernet address there); when that interface has more than one
 * address (usb0 also has the link-local 169.254.70.70 as usb0:1, for a laptop
 * that gave up on DHCP), the one on the asker's subnet. Nothing else: no services, no
 * announcing, no probing. An AAAA (IPv6) query gets an NSEC record saying the
 * name has only an A record (RFC 6762 6.1); without it macOS waits 5 s for an
 * IPv6 answer before every lookup. Interfaces come and go (usb0 is reconfigured on
 * every USB replug, Wi-Fi may be set up later), so group membership is
 * renewed on every interface every few seconds.
 *
 *   luckfox-mdns [NAME]          started by /etc/init.d/S52mdns
 *
 * Linux only. Built by buildroot/prepare_sdk.sh into both images.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define MDNS_PORT 5353
#define MAX_IFS 16

/* Decode the DNS name at off into out (dotted, lower case). Returns the
 * offset just past the name in the packet, or -1. Follows compression. */
static int dns_name(const uint8_t *p, int n, int off, char *out, int outsz)
{
    int end = -1, len = 0, hops = 0;
    while (off < n) {
        int l = p[off];
        if (l == 0) {
            if (end < 0) end = off + 1;
            out[len] = 0;
            return end;
        }
        if ((l & 0xc0) == 0xc0) {
            if (off + 1 >= n || ++hops > 16) return -1;
            if (end < 0) end = off + 2;
            off = ((l & 0x3f) << 8) | p[off + 1];
            continue;
        }
        if (l > 63 || off + 1 + l > n || len + l + 2 > outsz) return -1;
        if (len) out[len++] = '.';
        for (int i = 0; i < l; i++) out[len++] = (char)tolower(p[off + 1 + i]);
        off += 1 + l;
    }
    return -1;
}

static int put_name(uint8_t *p, int off, const char *name)   /* dotted -> labels */
{
    while (*name) {
        const char *dot = strchr(name, '.');
        int l = dot ? (int)(dot - name) : (int)strlen(name);
        p[off++] = (uint8_t)l;
        memcpy(p + off, name, (size_t)l);
        off += l;
        name += l + (dot ? 1 : 0);
    }
    p[off++] = 0;
    return off;
}

/* IPv4 addresses other than loopback: interface index, address and netmask */
static struct { int idx; struct in_addr addr, mask; } ifs[MAX_IFS];
static int n_ifs;

static void scan_interfaces(int s, struct in_addr group)
{
    struct ifreq buf[MAX_IFS];
    struct ifconf ifc = {.ifc_len = sizeof buf, .ifc_req = buf};
    n_ifs = 0;
    if (ioctl(s, SIOCGIFCONF, &ifc) < 0) return;
    for (int i = 0; i < ifc.ifc_len / (int)sizeof(struct ifreq) && n_ifs < MAX_IFS; i++) {
        struct ifreq *r = &buf[i];
        if (r->ifr_addr.sa_family != AF_INET) continue;
        struct in_addr a = ((struct sockaddr_in *)&r->ifr_addr)->sin_addr;
        if ((ntohl(a.s_addr) >> 24) == 127) continue;
        char dev[IFNAMSIZ];
        snprintf(dev, sizeof dev, "%s", r->ifr_name);
        dev[strcspn(dev, ":")] = 0;                       /* alias usb0:1 -> usb0 */
        int idx = (int)if_nametoindex(dev);
        if (idx <= 0) continue;
        struct ifreq mr;
        memset(&mr, 0, sizeof mr);
        snprintf(mr.ifr_name, sizeof mr.ifr_name, "%s", r->ifr_name);
        ifs[n_ifs].mask.s_addr = ioctl(s, SIOCGIFNETMASK, &mr) == 0
            ? ((struct sockaddr_in *)&mr.ifr_addr)->sin_addr.s_addr : htonl(0xffffff00);
        struct ip_mreqn m = {.imr_multiaddr = group, .imr_ifindex = idx};
        setsockopt(s, IPPROTO_IP, IP_ADD_MEMBERSHIP, &m, sizeof m);   /* EADDRINUSE: already in */
        ifs[n_ifs].idx = idx;
        ifs[n_ifs].addr = a;
        n_ifs++;
    }
}

/* this board's address to give an asker on interface ifidx: the one on the
 * asker's subnet, else the interface's first (main) address */
static struct in_addr pick(int ifidx, struct in_addr from)
{
    struct in_addr first = {0};
    for (int i = 0; i < n_ifs; i++) {
        if (ifs[i].idx != ifidx) continue;
        if (((ifs[i].addr.s_addr ^ from.s_addr) & ifs[i].mask.s_addr) == 0) return ifs[i].addr;
        if (!first.s_addr) first = ifs[i].addr;
    }
    return first;
}

int main(int argc, char **argv)
{
    char want[72];
    snprintf(want, sizeof want, "%.63s.local", argc > 1 ? argv[1] : "luckfox");
    for (char *c = want; *c; c++) *c = (char)tolower(*c);

    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    int one = 1, ttl = 255;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    setsockopt(s, IPPROTO_IP, IP_PKTINFO, &one, sizeof one);
    setsockopt(s, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(MDNS_PORT), .sin_addr.s_addr = htonl(INADDR_ANY)};
    if (bind(s, (struct sockaddr *)&a, sizeof a) < 0) {
        fprintf(stderr, "luckfox-mdns: cannot bind :%d: %s\n", MDNS_PORT, strerror(errno));
        return 1;
    }
    struct timeval tv = {.tv_sec = 5};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    fprintf(stderr, "luckfox-mdns: answering %s\n", want);

    struct in_addr group = {.s_addr = inet_addr("224.0.0.251")};
    time_t last_scan = 0;
    for (;;) {
        time_t now = time(NULL);
        if (now - last_scan >= 5 || now < last_scan) {
            scan_interfaces(s, group);
            last_scan = now;
        }

        uint8_t q[1500];
        char cbuf[256];
        struct sockaddr_in from;
        struct iovec iov = {.iov_base = q, .iov_len = sizeof q};
        struct msghdr mh = {.msg_name = &from, .msg_namelen = sizeof from, .msg_iov = &iov,
                            .msg_iovlen = 1, .msg_control = cbuf, .msg_controllen = sizeof cbuf};
        int n = (int)recvmsg(s, &mh, 0);
        if (n < 12 || (q[2] & 0x80)) continue;               /* timeout, runt, or a response */

        int ifidx = 0;
        for (struct cmsghdr *c = CMSG_FIRSTHDR(&mh); c; c = CMSG_NXTHDR(&mh, c))
            if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_PKTINFO)
                ifidx = ((struct in_pktinfo *)CMSG_DATA(c))->ipi_ifindex;
        struct in_addr me = pick(ifidx, from.sin_addr);
        if (!me.s_addr) {                                     /* new interface: rescan once */
            scan_interfaces(s, group);
            last_scan = time(NULL);
            me = pick(ifidx, from.sin_addr);
            if (!me.s_addr) continue;
        }

        int qd = (q[4] << 8) | q[5], off = 12, hit = 0;
        char name[256];
        for (int i = 0; i < qd && off > 0; i++) {
            off = dns_name(q, n, off, name, sizeof name);
            if (off < 0 || off + 4 > n) break;
            int type = (q[off] << 8) | q[off + 1];
            off += 4;
            if (!strcmp(name, want) && (type == 1 || type == 28 || type == 255)) hit |= type == 28 ? 2 : 1;
        }
        if (!hit) continue;

        /* Port 5353: a normal mDNS query, answer to the group on that
         * interface. Any other source port is a "legacy" one-shot resolver:
         * answer it directly, echoing its ID and question (RFC 6762 6.7). */
        int legacy = ntohs(from.sin_port) != MDNS_PORT;
        if (legacy && !(hit & 1)) continue;                   /* legacy: A queries only */
        uint8_t r[400] = {0};                                 /* worst case ~260 */
        int o = 12;
        if (legacy) {
            r[0] = q[0]; r[1] = q[1];
            r[5] = 1;                                         /* qdcount 1 */
            o = put_name(r, o, want);
            r[o++] = 0; r[o++] = 1; r[o++] = 0; r[o++] = 1;   /* A, IN */
        }
        r[2] = 0x84;                                          /* response, authoritative */
        r[7] = 1;                                             /* ancount 1 */
        o = put_name(r, o, want);
        uint32_t ttl_s = legacy ? 10 : 120;
        r[o++] = 0; r[o++] = 1;                               /* A */
        r[o++] = legacy ? 0x00 : 0x80; r[o++] = 1;            /* IN (+ cache flush) */
        r[o++] = (uint8_t)(ttl_s >> 24); r[o++] = (uint8_t)(ttl_s >> 16);
        r[o++] = (uint8_t)(ttl_s >> 8); r[o++] = (uint8_t)ttl_s;
        r[o++] = 0; r[o++] = 4;
        memcpy(r + o, &me.s_addr, 4);
        o += 4;
        if (!legacy) {
            /* additional: NSEC, "NAME has an A record and nothing else" */
            r[11] = 1;                                        /* arcount 1 */
            o = put_name(r, o, want);
            r[o++] = 0; r[o++] = 47;                          /* NSEC */
            r[o++] = 0x80; r[o++] = 1;                        /* IN + cache flush */
            r[o++] = 0; r[o++] = 0; r[o++] = 0; r[o++] = 120; /* TTL */
            int rdlen_at = o;
            o += 2;
            o = put_name(r, o, want);                         /* next name: itself */
            r[o++] = 0; r[o++] = 1; r[o++] = 0x40;            /* window 0, 1 byte, bit 1 = A */
            int rdlen = o - rdlen_at - 2;
            r[rdlen_at] = (uint8_t)(rdlen >> 8); r[rdlen_at + 1] = (uint8_t)rdlen;
        }
        struct ip_mreqn m = {.imr_ifindex = ifidx};
        setsockopt(s, IPPROTO_IP, IP_MULTICAST_IF, &m, sizeof m);
        struct sockaddr_in to = legacy ? from
            : (struct sockaddr_in){.sin_family = AF_INET, .sin_port = htons(MDNS_PORT), .sin_addr = group};
        sendto(s, r, (size_t)o, 0, (struct sockaddr *)&to, sizeof to);
    }
}
