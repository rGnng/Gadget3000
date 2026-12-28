#include "hal/hal_sdcard.h"
#include "core/sys_state.h"
#include "core/ssh_key.h"
#include "core/fonts.h"
#include "core/theme.h"
#include "ui/ui_shell.h"
#include "app_config.h"

#include <stdio.h>
#include <string.h>
#include <dirent.h>
#include <unistd.h>
#include <sys/stat.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "bsp/esp-bsp.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "esp_timer.h"
#include "esp_log.h"

static const char       *TAG          = "hal_sdcard";
static volatile bool     s_mounted    = false;
static bool              s_mon_started = false;
static bool              s_ever_loaded = false;
static SemaphoreHandle_t s_sd_mtx     = NULL;

static void ensure_mtx(void)
{
    if (!s_sd_mtx) s_sd_mtx = xSemaphoreCreateRecursiveMutex();
}

static void migrate_legacy_dir(const char *old_dir, const char *new_dir)
{
    DIR *d = opendir(old_dir);
    if (!d) return;
    struct dirent *ent;
    int moved = 0;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char src[300], dst[300];
        snprintf(src, sizeof(src), "%.120s/%.160s", old_dir, ent->d_name);
        snprintf(dst, sizeof(dst), "%.120s/%.160s", new_dir, ent->d_name);
        struct stat st;
        if (stat(dst, &st) != 0) {
            if (rename(src, dst) == 0) moved++;
        }
    }
    closedir(d);
    if (moved > 0) {
        ESP_LOGI(TAG, "Migrated %d item(s) from %s -> %s", moved, old_dir, new_dir);
    }
    rmdir(old_dir); /* Only removes if now empty */
}

void hal_sdcard_ensure_default_dirs(void)
{
    if (!s_mounted) return;
    mkdir(G3K_DIR_CONFIG, 0775);
    mkdir(G3K_DIR_SSH, 0775);
    mkdir(G3K_DIR_NOTES, 0775);
    mkdir(G3K_DIR_DCIM, 0775);
    mkdir(G3K_DIR_LOGS, 0775);
    mkdir(G3K_DIR_DICT, 0775);
    mkdir(G3K_DIR_FONTS, 0775);
    migrate_legacy_dir("/sdcard/Notes", G3K_DIR_NOTES);
    migrate_legacy_dir("/sdcard/DCIM",  G3K_DIR_DCIM);
    migrate_legacy_dir("/sdcard/Logs",  G3K_DIR_LOGS);
    g3k_ssh_key_ensure_test_key();
}

static void refresh_stats_locked(void)
{
    uint64_t total_mb = 0, free_mb = 0;
    char cname[16] = {0};

    if (s_mounted) {
        uint64_t total_b = 0, free_b = 0;
        if (esp_vfs_fat_info(BSP_SD_MOUNT_POINT, &total_b, &free_b) == ESP_OK) {
            total_mb = total_b / (1024ULL * 1024ULL);
            free_mb  = free_b  / (1024ULL * 1024ULL);
        }
        sdmmc_card_t *card = bsp_sdcard_get_handle();
        if (card) {
            strncpy(cname, card->cid.name, sizeof(cname) - 1);
        }
    }

    g3k_state_lock();
    g3k_state_t *s = g3k_state_get();
    s->sdcard.mounted  = s_mounted;
    s->sdcard.total_mb = total_mb;
    s->sdcard.free_mb  = free_mb;
    strncpy(s->sdcard.card_name, cname, sizeof(s->sdcard.card_name) - 1);
    s->sdcard.card_name[sizeof(s->sdcard.card_name) - 1] = '\0';
    g3k_state_unlock();
}

esp_err_t hal_sdcard_refresh_stats(void)
{
    ensure_mtx();
    if (xSemaphoreTakeRecursive(s_sd_mtx, pdMS_TO_TICKS(500)) != pdTRUE) return ESP_ERR_TIMEOUT;
    refresh_stats_locked();
    xSemaphoreGiveRecursive(s_sd_mtx);
    return ESP_OK;
}

static esp_err_t mount_internal(bool quiet_fail)
{
    ensure_mtx();
    if (xSemaphoreTakeRecursive(s_sd_mtx, pdMS_TO_TICKS(1500)) != pdTRUE) return ESP_ERR_TIMEOUT;

    if (s_mounted) {
        sdmmc_card_t *card = bsp_sdcard_get_handle();
        if (card && sdmmc_get_status(card) == ESP_OK) {
            refresh_stats_locked();
            xSemaphoreGiveRecursive(s_sd_mtx);
            return ESP_OK;
        }
        /* Card dropped offline — clean up before remounting */
        ESP_LOGW(TAG, "SD card handle unresponsive; cleaning up before remount");
        bsp_sdcard_unmount();
        s_mounted = false;
    }

    /* Use SDSPI (SPI3_HOST) exclusively so SD card never conflicts with ESP-Hosted SDIO (ESP32-C6) */
    bsp_sdcard_cfg_t cfg = {0};
    esp_err_t err = bsp_sdcard_sdspi_mount(&cfg);
    if (err == ESP_OK) {
        s_mounted = true;
        hal_sdcard_ensure_default_dirs();
        refresh_stats_locked();
        ESP_LOGI(TAG, "SD card mounted at %s", BSP_SD_MOUNT_POINT);
    } else {
        /* Release SPI bus & LDO allocated inside bsp_sdcard_sdspi_mount() so future retries succeed */
        bsp_sdcard_unmount();
        s_mounted = false;
        refresh_stats_locked();
        if (!quiet_fail) {
            ESP_LOGW(TAG, "SD card mount failed (%s)", esp_err_to_name(err));
        }
    }

    xSemaphoreGiveRecursive(s_sd_mtx);
    return err;
}

esp_err_t hal_sdcard_mount(void)
{
    int64_t t0 = esp_timer_get_time();
    esp_err_t err = mount_internal(false);
    if (err == ESP_OK) {
        s_ever_loaded = true;
        return ESP_OK;
    }
    /* Retry once on fast transient errors (<500ms); avoid blocking boot for ~10s on 3.3s ACMD41 timeouts.
     * Background sdcard_monitor_task() continues retrying every 2.5s and hot-loads SD fonts when ready. */
    if ((esp_timer_get_time() - t0) < 500000LL) {
        vTaskDelay(pdMS_TO_TICKS(150));
        err = mount_internal(false);
        if (err == ESP_OK) {
            s_ever_loaded = true;
            return ESP_OK;
        }
    }
    return err;
}

esp_err_t hal_sdcard_unmount(void)
{
    ensure_mtx();
    if (xSemaphoreTakeRecursive(s_sd_mtx, pdMS_TO_TICKS(1500)) != pdTRUE) return ESP_ERR_TIMEOUT;
    if (!s_mounted) {
        xSemaphoreGiveRecursive(s_sd_mtx);
        return ESP_OK;
    }
    esp_err_t err = bsp_sdcard_unmount();
    s_mounted = false;
    refresh_stats_locked();
    ESP_LOGI(TAG, "SD card unmounted");
    xSemaphoreGiveRecursive(s_sd_mtx);
    return err;
}

bool hal_sdcard_is_mounted(void)
{
    return s_mounted;
}

/* Background health monitor: detects card removal/dropout and automatically remounts */
static void sdcard_monitor_task(void *arg)
{
    (void)arg;
    int miss_cnt = 0;

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(2500));
        ensure_mtx();

        if (s_mounted) {
            if (xSemaphoreTakeRecursive(s_sd_mtx, pdMS_TO_TICKS(400)) == pdTRUE) {
                sdmmc_card_t *card = bsp_sdcard_get_handle();
                esp_err_t st = card ? sdmmc_get_status(card) : ESP_ERR_INVALID_STATE;
                if (st == ESP_OK) {
                    miss_cnt = 0;
                } else {
                    miss_cnt++;
                    if (miss_cnt >= 2) {
                        ESP_LOGW(TAG, "SD card offline (%s), unmounting for auto-remount", esp_err_to_name(st));
                        bsp_sdcard_unmount();
                        s_mounted = false;
                        miss_cnt  = 0;
                        refresh_stats_locked();
                    }
                }
                xSemaphoreGiveRecursive(s_sd_mtx);
            }
        } else {
            if (mount_internal(true) == ESP_OK) {
                miss_cnt = 0;
                if (!s_ever_loaded) {
                    s_ever_loaded = true;
                    g3k_state_load_sd();
                }
                /* If SD fonts were unavailable at boot (late mount / card inserted), load them now */
                if (!g3k_fonts_has_sd_ttf()) {
                    g3k_state_lock();
                    int fd = g3k_state_get()->settings.font_delta;
                    g3k_state_unlock();
                    if (bsp_display_lock(1000)) {
                        g3k_fonts_set_delta(fd);
                        g3k_theme_set(g3k_theme_get());
                        ui_shell_refresh_fonts();
                        bsp_display_unlock();
                    }
                }
                ESP_LOGI(TAG, "SD card auto-remounted");
            }
        }
    }
}

void hal_sdcard_start_monitor(void)
{
    if (s_mon_started) return;
    s_mon_started = true;
    ensure_mtx();
    xTaskCreate(sdcard_monitor_task, "g3k_sdmon", 4096, NULL, 2, NULL);
}
