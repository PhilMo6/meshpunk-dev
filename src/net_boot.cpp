// net_boot.cpp — net_boot_crypto_residents() and net_boot_residents()
// (net_boot.h).
//
// The blocks and the ESP-IDF code that makes each (components/ in the IDF):
//  - lwIP per-task semaphore: sys_thread_sem_get() (lwip/port/freertos/
//    sys_arch.c) -> sys_thread_sem_init(): mem_malloc() of the handle slot,
//    xSemaphoreCreateBinary(), pthread_setspecific() under the key sys_init()
//    created (pthread/pthread_local_storage.c allocates the task's value
//    list and entry). It is what LWIP_NETCONN_THREAD_SEM_GET() expands to
//    (lwip/port/include/lwipopts.h). Freed when the task ends; the loop task
//    never ends. The key exists once tcpip_init() has run, inside
//    esp_netif_init() (esp_netif/lwip/esp_netif_lwip.c), which also makes
//    sys_thread_tcpip(LWIP_CORE_IS_TCPIP_INITIALIZED) true.
//  - Big-number lock: esp_mpi_enable_hardware_hw_op() (mbedtls/port/bignum/
//    bignum_alt.c) -> esp_crypto_mpi_lock_acquire() (esp_security/src/
//    esp_crypto_lock.c): the newlib lock is made at its first acquire.
//  - Big-number interrupt: esp_mpi_isr_initialise() (mbedtls/port/bignum/
//    esp_bignum.c) -> esp_intr_alloc(ETS_RSA_INTR_SOURCE): a vector
//    descriptor (esp_hw_support/intr_alloc.c, get_desc_for_int), bound to the
//    calling core. Only esp_mpi_exp_mod() calls it, from
//    mbedtls_mpi_exp_mod(); an odd modulus and a non-zero exponent take the
//    hardware path (esp_mpi_exp_mod() returns before it otherwise). That
//    path also acquires the big-number lock.
//  - AES interrupt: esp_aes_init() (mbedtls/port/aes/esp_aes_common.c; it is
//    mbedtls_aes_init, mbedtls/port/include/aes_alt.h) -> esp_aes_intr_alloc()
//    (mbedtls/port/aes/dma/esp_aes_dma_core.c) -> esp_intr_alloc(
//    ETS_AES_INTR_SOURCE), bound to the calling core.
// Both interrupt allocations abort() when they fail. The crypto calls run on
// core 1 through board_run_on_core1() (boards/core1_job.h), so both
// interrupts bind to core 1. They need no IP stack; the semaphore does.

#include "net_boot.h"

#include <Arduino.h>
#include <esp_heap_caps.h>
#include <lwip/sys.h>        // sys_thread_sem_get, sys_thread_tcpip (arch/sys_arch.h)
#include <mbedtls/bignum.h>
#include <mbedtls/aes.h>

#include "meshpunk_sync.h"   // SLog
#include "boards/core1_job.h"

static bool s_crypto_made = false;
static bool s_sem_made = false;

// Core 1: 2^3 mod 5 on the big-number hardware, then an AES context made and
// freed. *arg receives mbedtls_mpi_exp_mod's result (0 = the hardware ran).
static void crypto_residents_job(void* arg) {
    int* result = (int*)arg;
    mbedtls_mpi x, a, e, n;
    mbedtls_mpi_init(&x);
    mbedtls_mpi_init(&a);
    mbedtls_mpi_init(&e);
    mbedtls_mpi_init(&n);
    int r = mbedtls_mpi_lset(&a, 2);
    if (r == 0) r = mbedtls_mpi_lset(&e, 3);
    if (r == 0) r = mbedtls_mpi_lset(&n, 5);
    if (r == 0) r = mbedtls_mpi_exp_mod(&x, &a, &e, &n, NULL);
    mbedtls_mpi_free(&x);
    mbedtls_mpi_free(&a);
    mbedtls_mpi_free(&e);
    mbedtls_mpi_free(&n);
    *result = r;

    mbedtls_aes_context aes;
    mbedtls_aes_init(&aes);
    mbedtls_aes_free(&aes);
}

void net_boot_crypto_residents(void) {
    if (s_crypto_made) return;
    s_crypto_made = true;
    const unsigned free0 = (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    const unsigned big0  = (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);

    int mpi = -1;
    if (!board_run_on_core1(crypto_residents_job, &mpi)) {
        SLog.println("[NETBOOT] FAIL: the core-1 job did not run: no crypto block made");
    } else if (mpi != 0) {
        SLog.printf("[NETBOOT] FAIL: mbedtls_mpi_exp_mod returned -0x%04x: the big-number lock and interrupt may not be made\n",
                    (unsigned)-mpi);
    }
    // The job's task deletes itself after it gives its semaphore, and an
    // idle task frees its 8 KB stack: the figures below are read after that.
    vTaskDelay(pdMS_TO_TICKS(20));

    SLog.printf("[NETBOOT] crypto residents made: int free %u -> %u B, largest %u -> %u B\n",
                free0, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                big0, (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
}

void net_boot_residents(void) {
    if (s_sem_made) return;
    if (!sys_thread_tcpip(LWIP_CORE_IS_TCPIP_INITIALIZED)) {
        SLog.println("[NETBOOT] the IP stack is not up: no semaphore made");
        return;
    }
    s_sem_made = true;
    if (sys_thread_sem_get())
        SLog.println("[NETBOOT] the loop task's lwIP semaphore is made");
    else
        SLog.println("[NETBOOT] FAIL: the loop task's lwIP semaphore was not made");
}
