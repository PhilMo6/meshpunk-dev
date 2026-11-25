// core1_job.cpp — board_run_on_core1() (core1_job.h).

#include "core1_job.h"

#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include "../meshpunk_sync.h"   // SLog

struct Core1Job {
  void (*fn)(void*);
  void* arg;
  SemaphoreHandle_t done;
};

static void core1_job_task(void* p) {
  Core1Job* job = (Core1Job*)p;
  job->fn(job->arg);
  xSemaphoreGive(job->done);
  vTaskDelete(NULL);
}

bool board_run_on_core1(void (*fn)(void*), void* arg) {
  Core1Job job = { fn, arg, xSemaphoreCreateBinary() };
  if (!job.done) {
    SLog.println("[CORE1] FAIL: init job: no semaphore");
    return false;
  }
  // 8 KB covers LovyanGFX's panel init and esp_vfs_fat_sdmmc_mount (card
  // init + f_mount) plus SLog's 224-byte format buffer.
  if (xTaskCreatePinnedToCore(core1_job_task, "core1_job", 8192, &job,
                              uxTaskPriorityGet(NULL), NULL, 1) != pdPASS) {
    vSemaphoreDelete(job.done);
    SLog.println("[CORE1] FAIL: init job: task create");
    return false;
  }
  xSemaphoreTake(job.done, portMAX_DELAY);
  vSemaphoreDelete(job.done);
  return true;
}
