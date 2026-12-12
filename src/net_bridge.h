#pragma once

// Sockets (lwIP, over WiFi or the P4's Ethernet), each tracked in its
// owner's table: a game run's (the module-facing host_* calls, declared with
// the rest of the host contract in elf_host.h) or a plugin's (the net_*
// calls of plugin_abi.h). Closing one owner's sockets leaves every other
// owner's open: a game's exit leaves a resident plugin's listener as it
// was. Kept in its own translation unit so lwIP's socket headers stay out of
// the callers.

#define NET_MAX_SOCKS 4   // sockets one owner holds at once

// One owner's sockets. Touched only by the owner's task, and by its closer
// once that task has stopped using them.
struct NetOwner {
    int         socks[NET_MAX_SOCKS];   // -1 = slot free
    int         n;                      // sockets held
    bool        keep_awake;             // its first socket switches WiFi modem sleep off until its last close
    bool        awake;                  // it holds one keep-awake begin (radio/wifi_radio.h)
    const char* name;                   // for the log
};

// An owner that holds no socket. keep_awake: the module's run takes the
// WiFi seam's keep-awake for its sockets; a plugin does not (it runs beside
// the UI, where a Bluetooth stack start can come while a hold lasts, which
// the keep-awake does not allow for: radio/ble_transport.cpp's scan notes).
void net_bridge_owner_init(NetOwner* o, const char* name, bool keep_awake);

// Close every socket the owner holds, a console line each, and end its
// keep-awake.
void net_bridge_owner_close_all(NetOwner* o);

// TCP for an owner, the module's contract (elf_host.h): every socket is
// non-blocking. listen -> listening socket or -1; accept -> a connected
// socket (Nagle off) or -1 when nothing is pending; send -> bytes accepted
// (may be short), 0 would-block, -1 closed or error; recv -> bytes, 0 none
// yet, -1 closed or error; close frees one of the owner's sockets.
int  net_bridge_listen(NetOwner* o, int port);
int  net_bridge_accept(NetOwner* o, int lsock, unsigned* ip, int* port);
int  net_bridge_send(NetOwner* o, int sock, const void* data, int len);
int  net_bridge_recv(NetOwner* o, int sock, void* buf, int max);
void net_bridge_close(NetOwner* o, int sock);

// Close every socket a module left open and restore WiFi modem sleep.
// elf_host calls it after every module run (normal exit, exit() longjmp,
// crash) — a module has no other way to leak a socket or a bound port.
void net_bridge_close_all();
