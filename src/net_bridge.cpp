// Sockets of the ELF modules and the plugins (contract: net_bridge.h): WiFi
// state + lwIP UDP/TCP. The module-facing contract is documented in
// elf_host.h next to the other host_exports; elf_host.cpp lists them in its
// table. The plugin calls (plugin_abi.h) run on the owner functions below.
// Kept apart from the callers so lwIP's socket headers (and their POSIX-name
// macros) stay out of them. Socket idioms follow the Arduino WiFi library's
// own (WiFiUdp.cpp / WiFiClient.cpp / WiFiServer.cpp on this framework).
//
// Every socket is tracked in its owner's table (NET_MAX_SOCKS): a module's in
// s_module, so net_bridge_close_all() can reclaim it after the run whatever
// way the module ended; a plugin's in its session, closed at its unload. The
// module's first tracked socket keeps WiFi modem sleep off for the run (the
// WiFi seam's keep-awake, radio/wifi_radio.h): the Arduino default
// (WIFI_PS_MIN_MODEM) lets the radio doze between beacons, which adds up to a
// beacon interval of receive latency per packet — fine for a download, fatal
// for a lockstep game. The last close ends the keep-awake, which puts the
// mode in force before back. The seam leaves sleep on while the Bluetooth
// stack is up: with Bluetooth enabled, WIFI_PS_NONE makes the WiFi library
// (libpp's pm_set_sleep_type on the S3 boards) call abort().

#include "net_bridge.h"
#include "elf_host.h"
#include "meshpunk_sync.h"   // SLog

#include "radio/wifi_radio.h"   // keep-awake: wifi_radio_awake_begin / _end
#include "ethernet.h"   // net_is_up / net_local_ip: WiFi or Ethernet
#include <lwip/sockets.h>
#include <lwip/netdb.h>
#include <lwip/inet.h>
#include <errno.h>
#include <string.h>

// The module's sockets: one table for the run.
static NetOwner s_module = { { -1, -1, -1, -1 }, 0, true, false, "the module" };

// Modem sleep off for the owner's sockets: one keep-awake begin.
static void ps_off_begin(NetOwner* o) {
    wifi_radio_awake_begin();
    o->awake = true;
}

// The end that matches ps_off_begin's begin; nothing when the owner holds
// none.
static void ps_off_end(NetOwner* o) {
    if (!o->awake) return;
    wifi_radio_awake_end();
    o->awake = false;
}

static bool tracked(const NetOwner* o, int fd) {
    if (fd < 0) return false;
    for (int i = 0; i < NET_MAX_SOCKS; i++)
        if (o->socks[i] == fd) return true;
    return false;
}

// Adopt a freshly opened socket; a full table closes it and reports -1.
static int track(NetOwner* o, int fd) {
    if (fd < 0) return -1;
    for (int i = 0; i < NET_MAX_SOCKS; i++) {
        if (o->socks[i] < 0) {
            if (o->n == 0 && o->keep_awake) ps_off_begin(o);
            o->socks[i] = fd;
            o->n++;
            return fd;
        }
    }
    close(fd);
    SLog.printf("[net] socket table of %s full\n", o->name);
    return -1;
}

static void untrack(NetOwner* o, int fd) {
    for (int i = 0; i < NET_MAX_SOCKS; i++) {
        if (o->socks[i] == fd) {
            o->socks[i] = -1;
            o->n--;
            if (o->n == 0) ps_off_end(o);
            return;
        }
    }
}

void net_bridge_owner_init(NetOwner* o, const char* name, bool keep_awake) {
    for (int i = 0; i < NET_MAX_SOCKS; i++) o->socks[i] = -1;
    o->n = 0;
    o->keep_awake = keep_awake;
    o->awake = false;
    o->name = name;
}

void net_bridge_owner_close_all(NetOwner* o) {
    for (int i = 0; i < NET_MAX_SOCKS; i++) {
        if (o->socks[i] >= 0) {
            SLog.printf("[net] closing socket %d left open by %s\n", o->socks[i], o->name);
            close(o->socks[i]);
            o->socks[i] = -1;
        }
    }
    o->n = 0;
    ps_off_end(o);
}

void net_bridge_close_all() { net_bridge_owner_close_all(&s_module); }

static void set_nonblock(int fd) {
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
}

static void fill_addr(struct sockaddr_in* a, unsigned ip, int port) {
    memset(a, 0, sizeof(*a));
    a->sin_family = AF_INET;
    a->sin_port = htons((uint16_t)port);
    a->sin_addr.s_addr = htonl(ip);
}

static bool would_block() {
    return errno == EWOULDBLOCK || errno == EAGAIN || errno == EINPROGRESS;
}

extern "C" {

int host_net_status(void) {
    return net_is_up() ? 1 : 0;
}

unsigned host_net_local_ip(void) {
    if (!net_is_up()) return 0;
    // IPAddress's uint32 is the address in memory order = network order.
    return ntohl((uint32_t)net_local_ip());
}

unsigned host_net_resolve(const char* name) {
    if (!name || !*name) return 0;
    uint32_t a = ipaddr_addr(name);            // dotted quad: no lookup
    if (a != IPADDR_NONE) return ntohl(a);
    if (!net_is_up()) return 0;
    struct hostent* h = lwip_gethostbyname(name);
    if (!h || !h->h_addr_list || !h->h_addr_list[0]) return 0;
    struct in_addr in;
    memcpy(&in, h->h_addr_list[0], sizeof(in));
    return ntohl(in.s_addr);
}

int host_udp_open(int port) {
    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a;
    fill_addr(&a, INADDR_ANY, port < 0 ? 0 : port);
    if (bind(fd, (struct sockaddr*)&a, sizeof(a)) < 0) {
        close(fd);
        return -1;
    }
    set_nonblock(fd);
    return track(&s_module, fd);
}

int host_udp_send(int sock, unsigned ip, int port, const void* data, int len) {
    if (!tracked(&s_module, sock) || !data || len < 0) return -1;
    struct sockaddr_in a;
    fill_addr(&a, ip, port);
    int n = sendto(sock, data, (size_t)len, 0, (struct sockaddr*)&a, sizeof(a));
    if (n < 0) return would_block() ? 0 : -1;
    return n;
}

int host_udp_recv(int sock, unsigned* ip, int* port, void* buf, int max) {
    if (!tracked(&s_module, sock) || !buf || max <= 0) return -1;
    struct sockaddr_in a;
    socklen_t alen = sizeof(a);
    int n = recvfrom(sock, buf, (size_t)max, MSG_DONTWAIT,
                     (struct sockaddr*)&a, &alen);
    if (n < 0) return would_block() ? 0 : -1;
    if (ip)   *ip   = ntohl(a.sin_addr.s_addr);
    if (port) *port = ntohs(a.sin_port);
    return n;
}

int host_tcp_connect(unsigned ip, int port, int timeout_ms) {
    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) return -1;
    set_nonblock(fd);
    struct sockaddr_in a;
    fill_addr(&a, ip, port);
    int r = lwip_connect(fd, (struct sockaddr*)&a, sizeof(a));
    if (r < 0 && errno != EINPROGRESS) {
        close(fd);
        return -1;
    }
    if (r < 0) {
        // In progress: writable within timeout_ms means the handshake ended;
        // SO_ERROR says how.
        if (timeout_ms < 0) timeout_ms = 0;
        fd_set wf;
        FD_ZERO(&wf);
        FD_SET(fd, &wf);
        struct timeval tv;
        tv.tv_sec  = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
        r = select(fd + 1, NULL, &wf, NULL, &tv);
        int err = 0;
        socklen_t elen = sizeof(err);
        if (r <= 0 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) < 0 || err != 0) {
            close(fd);
            return -1;
        }
    }
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    return track(&s_module, fd);
}

int host_tcp_listen(int port)                            { return net_bridge_listen(&s_module, port); }
int host_tcp_accept(int lsock, unsigned* ip, int* port)  { return net_bridge_accept(&s_module, lsock, ip, port); }
int host_tcp_send(int sock, const void* data, int len)   { return net_bridge_send(&s_module, sock, data, len); }
int host_tcp_recv(int sock, void* buf, int max)          { return net_bridge_recv(&s_module, sock, buf, max); }
void host_net_close(int sock)                            { net_bridge_close(&s_module, sock); }

} // extern "C"

int net_bridge_listen(NetOwner* o, int port) {
    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a;
    fill_addr(&a, INADDR_ANY, port);
    if (bind(fd, (struct sockaddr*)&a, sizeof(a)) < 0 || listen(fd, 2) < 0) {
        close(fd);
        return -1;
    }
    set_nonblock(fd);
    return track(o, fd);
}

int net_bridge_accept(NetOwner* o, int lsock, unsigned* ip, int* port) {
    if (!tracked(o, lsock)) return -1;
    struct sockaddr_in a;
    socklen_t alen = sizeof(a);
    int fd = lwip_accept(lsock, (struct sockaddr*)&a, &alen);
    if (fd < 0) return -1;                      // nothing pending (or error)
    set_nonblock(fd);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    if (ip)   *ip   = ntohl(a.sin_addr.s_addr);
    if (port) *port = ntohs(a.sin_port);
    return track(o, fd);
}

int net_bridge_send(NetOwner* o, int sock, const void* data, int len) {
    if (!tracked(o, sock) || !data || len < 0) return -1;
    int n = send(sock, data, (size_t)len, MSG_DONTWAIT);
    if (n < 0) return would_block() ? 0 : -1;
    return n;
}

int net_bridge_recv(NetOwner* o, int sock, void* buf, int max) {
    if (!tracked(o, sock) || !buf || max <= 0) return -1;
    int n = recv(sock, buf, (size_t)max, MSG_DONTWAIT);
    if (n == 0) return -1;                      // orderly close by the peer
    if (n < 0) return would_block() ? 0 : -1;
    return n;
}

void net_bridge_close(NetOwner* o, int sock) {
    if (!tracked(o, sock)) return;
    close(sock);
    untrack(o, sock);
}
