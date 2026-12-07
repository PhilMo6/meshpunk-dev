// net_boot.h — the network code's long-lived small blocks, made at times of
// the firmware's choosing.
//
// The first TLS connection and the first socket use of a boot make small
// internal-RAM blocks that stay for the rest of the boot (the big-number
// hardware's lock and interrupt, the AES interrupt, an lwIP semaphore per
// task). Left to themselves they land behind whatever the first download
// has allocated and split the free space it gives back.

#pragma once

// Makes, on core 1, the big-number hardware's lock and interrupt and the AES
// interrupt, and logs one line with the internal free and largest-block
// figures before and after. Called once from setup(), right after the
// Bluetooth controller's boot cycle, before the task stacks are reserved. A
// second call does nothing.
void net_boot_crypto_residents(void);

// Makes the loop task's lwIP per-task semaphore. Called on the loop task by
// whatever brings the IP stack up first: wifi_radio_up()
// (radio/wifi_radio.h) after the radio's start and ethernet_begin()
// (ethernet.h) after the port's start. The IP stack must be up
// (esp_netif_init() has run); a call before that makes nothing and logs
// why. After the call that made it, a call does nothing.
void net_boot_residents(void);
