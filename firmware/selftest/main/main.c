/*
 * Board self-test for the ESP32-P4X-Function-EV-Board (ESP32-P4, revision v3.x).
 *
 * Derived from Espressif's "hello_world" example (SPDX-License-Identifier: CC0-1.0).
 *
 * The board has no LED that software can switch, so this program reports over
 * the USB cable instead. It checks the chip's main parts, prints PASS or FAIL
 * for each one, and then restarts after a countdown.
 */
#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_mac.h"
#include "esp_psram.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define EXPECTED_FLASH_SIZE (16ULL * 1024 * 1024) /* 16 MB, as fitted on the board */
#define EXPECTED_PSRAM_SIZE (32ULL * 1024 * 1024) /* 32 MB, as fitted on the board */
#define PSRAM_TEST_SIZE     (1024 * 1024)         /* bytes to write and read back */
#define SRAM_TEST_SIZE      (128 * 1024)

static int s_checks_run;
static int s_checks_failed;

static void check(const char *name, bool passed)
{
    s_checks_run++;
    if (!passed) {
        s_checks_failed++;
    }
    printf("  [%s] %s\n", passed ? "PASS" : "FAIL", name);
    fflush(stdout);
}

/* Write a pattern to memory and read it back. */
static bool memory_roundtrip(uint32_t *words, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        words[i] = (uint32_t)i * 2654435761u + 0x5a5a5a5au;
    }
    for (size_t i = 0; i < count; i++) {
        if (words[i] != (uint32_t)i * 2654435761u + 0x5a5a5a5au) {
            return false;
        }
    }
    return true;
}

static void test_memory(const char *label, uint32_t caps, size_t size)
{
    uint32_t *memory = heap_caps_malloc(size, caps | MALLOC_CAP_8BIT);
    if (memory == NULL) {
        printf("  could not reserve %u bytes of memory\n", (unsigned)size);
        check(label, false);
        return;
    }
    check(label, memory_roundtrip(memory, size / sizeof(uint32_t)));
    heap_caps_free(memory);
}

static void second_core_task(void *argument)
{
    xTaskNotifyGive((TaskHandle_t)argument);
    vTaskDelete(NULL);
}

/* Start a task that is pinned to CPU core 1 and wait for it to signal us. */
static bool second_core_runs_a_task(void)
{
    TaskHandle_t task = NULL;
    BaseType_t created = xTaskCreatePinnedToCore(second_core_task, "core1", 3072,
                                                 xTaskGetCurrentTaskHandle(), 5, &task, 1);
    if (created != pdPASS) {
        return false;
    }
    return ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(5000)) == 1;
}

static void test_processor(void)
{
    esp_chip_info_t chip;
    esp_chip_info(&chip);
    printf("Processor: %s, silicon revision v%u.%u\n", CONFIG_IDF_TARGET,
           (unsigned)chip.revision / 100, (unsigned)chip.revision % 100);
    check("both CPU cores are enabled", chip.cores == 2);
    check("a task runs on the second CPU core", second_core_runs_a_task());
}

static void test_flash(void)
{
    uint32_t flash_size = 0;
    esp_err_t err = esp_flash_get_size(NULL, &flash_size);
    printf("Flash memory: %" PRIu32 " MB\n", flash_size / (1024 * 1024));
    check("flash memory size could be read", err == ESP_OK);
    check("flash memory is the expected 16 MB", err == ESP_OK && flash_size == EXPECTED_FLASH_SIZE);
}

static void test_psram(void)
{
    bool working = esp_psram_is_initialized();
    size_t size = working ? esp_psram_get_size() : 0;
    printf("Extra RAM (PSRAM): %s, %u MB\n", working ? "working" : "not found",
           (unsigned)(size / (1024 * 1024)));
    check("extra RAM (PSRAM) is working", working);
    check("extra RAM is the expected 32 MB", size == EXPECTED_PSRAM_SIZE);
    if (working) {
        test_memory("extra RAM can store and return data", MALLOC_CAP_SPIRAM, PSRAM_TEST_SIZE);
    }
}

static void test_sram(void)
{
    printf("Free internal RAM: %" PRIu32 " KB\n",
           (uint32_t)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));
    test_memory("internal RAM can store and return data", MALLOC_CAP_INTERNAL, SRAM_TEST_SIZE);
}

static void test_mac(void)
{
    static const uint8_t empty[6] = { 0 };
    static const uint8_t erased[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
    uint8_t mac[6] = { 0 };
    bool read = esp_read_mac(mac, ESP_MAC_EFUSE_FACTORY) == ESP_OK;
    printf("Network address (MAC): %02x:%02x:%02x:%02x:%02x:%02x\n",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    check("the chip has its factory network address (MAC)",
          read && memcmp(mac, empty, sizeof(mac)) != 0 && memcmp(mac, erased, sizeof(mac)) != 0);
}

void app_main(void)
{
    printf("\nESP32-P4X-Function-EV-Board self-test, built " __DATE__ " " __TIME__ "\n\n");

    test_processor();
    test_flash();
    test_psram();
    test_sram();
    test_mac();

    printf("\n========================================\n");
    if (s_checks_failed == 0) {
        printf(" BOARD SELF-TEST: PASSED  (%d of %d checks)\n", s_checks_run, s_checks_run);
    } else {
        printf(" BOARD SELF-TEST: FAILED  (%d of %d checks failed)\n", s_checks_failed, s_checks_run);
    }
    printf("========================================\n\n");

    for (int i = 10; i >= 0; i--) {
        printf("Restarting in %d seconds...\n", i);
        vTaskDelay(1000 / portTICK_PERIOD_MS);
    }
    printf("Restarting now.\n");
    fflush(stdout);
    esp_restart();
}
