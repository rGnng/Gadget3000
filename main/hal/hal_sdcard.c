#include "hal/hal_sdcard.h"
#include "core/sys_state.h"
#include "core/ssh_key.h"
#include "app_config.h"

#include <string.h>
#include <sys/stat.h>
#include "bsp/esp-bsp.h"
#include "esp_vfs_fat.h"
#include "esp_log.h"

static const char *TAG = "hal_sdcard";
static bool s_mounted = false;

void hal_sdcard_ensure_default_dirs(void)
{
    if (!s_mounted) return;
    mkdir(G3K_DIR_CONFIG, 0775);
    mkdir(G3K_DIR_SSH, 0775);
    mkdir(G3K_DIR_NOTES, 0775);
    mkdir(G3K_DIR_DCIM, 0775);
    mkdir(G3K_DIR_LOGS, 0775);
    g3k_ssh_key_ensure_test_key();
}

esp_err_t hal_sdcard_refresh_stats(void)
{
    g3k_state_lock();
    g3k_state_t *s = g3k_state_get();
    s->sdcard.mounted = s_mounted;
    if (!s_mounted) {
        s->sdcard.total_mb = 0;
        s->sdcard.free_mb = 0;
        s->sdcard.card_name[0] = '\0';
        g3k_state_unlock();
        return ESP_OK;
    }

    uint64_t total_b = 0, free_b = 0;
    if (esp_vfs_fat_info(BSP_SD_MOUNT_POINT, &total_b, &free_b) == ESP_OK) {
        s->sdcard.total_mb = total_b / (1024ULL * 1024ULL);
        s->sdcard.free_mb  = free_b  / (1024ULL * 1024ULL);
    }
    sdmmc_card_t *card = bsp_sdcard_get_handle();
    if (card) {
        strncpy(s->sdcard.card_name, card->cid.name, sizeof(s->sdcard.card_name) - 1);
        s->sdcard.card_name[sizeof(s->sdcard.card_name) - 1] = '\0';
    }
    g3k_state_unlock();
    return ESP_OK;
}

esp_err_t hal_sdcard_mount(void)
{
    if (s_mounted) {
        hal_sdcard_refresh_stats();
        return ESP_OK;
    }
    /* Use SDSPI (SPI3_HOST) so SD card never conflicts with ESP-Hosted SDIO (ESP32-C6) */
    bsp_sdcard_cfg_t cfg = {0};
    esp_err_t err = bsp_sdcard_sdspi_mount(&cfg);
    if (err != ESP_OK) {
        err = bsp_sdcard_mount();
    }
    if (err == ESP_OK) {
        s_mounted = true;
        hal_sdcard_ensure_default_dirs();
        hal_sdcard_refresh_stats();
        ESP_LOGI(TAG, "SD card mounted at %s", BSP_SD_MOUNT_POINT);
    } else {
        s_mounted = false;
        hal_sdcard_refresh_stats();
        ESP_LOGW(TAG, "SD card mount failed (%s)", esp_err_to_name(err));
    }
    return err;
}

esp_err_t hal_sdcard_unmount(void)
{
    if (!s_mounted) return ESP_OK;
    esp_err_t err = bsp_sdcard_unmount();
    s_mounted = false;
    hal_sdcard_refresh_stats();
    ESP_LOGI(TAG, "SD card unmounted");
    return err;
}

bool hal_sdcard_is_mounted(void)
{
    return s_mounted;
}
