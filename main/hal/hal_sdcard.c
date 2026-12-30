#include "hal/hal_sdcard.h"
#include "hal/hal_power.h"
#include "core/sys_state.h"
#include "core/ssh_key.h"
#include "core/fonts.h"
#include "core/theme.h"
#include "ui/ui_shell.h"
#include "app_config.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "bsp/esp-bsp.h"
#include "driver/gpio.h"
#include "driver/sdspi_host.h"
#include "driver/spi_master.h"
#include "esp_ldo_regulator.h"
#include "esp_system.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "esp_timer.h"
#include "esp_log.h"

static const char               *TAG           = "hal_sdcard";
static volatile bool             s_mounted     = false;
static bool                      s_mon_started = false;
static bool                      s_spi_inited  = false;
static bool                      s_shutdown_reg = false;
static sdmmc_card_t             *s_card        = NULL;
static esp_ldo_channel_handle_t  s_ldo4        = NULL;
static SemaphoreHandle_t         s_sd_mtx      = NULL;

static void ensure_mtx(void)
{
    if (!s_sd_mtx) s_sd_mtx = xSemaphoreCreateRecursiveMutex();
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
    mkdir(G3K_DIR_APPS, 0775);
    mkdir(G3K_DIR_FONTS, 0775);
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
        if (s_card) {
            strncpy(cname, s_card->cid.name, sizeof(cname) - 1);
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

/* ==================== CLEAN SDSPI + LDO4 DRIVER ==================== */
static void sd_unmount_hw_locked(void)
{
    if (s_card) {
        esp_vfs_fat_sdcard_unmount(BSP_SD_MOUNT_POINT, s_card);
        s_card = NULL;
    }
    if (s_spi_inited) {
        spi_bus_free(BSP_SDSPI_HOST);
        s_spi_inited = false;
    }
    s_mounted = false;
}

static void sd_ensure_ldo_on(void)
{
    if (s_ldo4) return;
    esp_ldo_channel_config_t cfg = {
        .chan_id    = 4,
        .voltage_mv = 3300,
    };
    if (esp_ldo_acquire_channel(&cfg, &s_ldo4) == ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(25));
    } else {
        ESP_LOGW(TAG, "Failed to acquire LDO4 at 3300mV");
    }
}

static void sd_set_pins_pullup(void)
{
    static const gpio_num_t k_pu_pins[] = {
        BSP_SD_SPI_MISO,
        BSP_SD_SPI_MOSI,
        BSP_SD_SPI_CS,
    };
    for (size_t i = 0; i < sizeof(k_pu_pins) / sizeof(k_pu_pins[0]); i++) {
        gpio_set_pull_mode(k_pu_pins[i], GPIO_PULLUP_ONLY);
    }
}

static esp_err_t sd_mount_sdspi_once_locked(void)
{
    sd_ensure_ldo_on();
    sd_set_pins_pullup();

    const spi_bus_config_t buscfg = {
        .sclk_io_num     = BSP_SD_SPI_CLK,
        .mosi_io_num     = BSP_SD_SPI_MOSI,
        .miso_io_num     = BSP_SD_SPI_MISO,
        .quadwp_io_num   = GPIO_NUM_NC,
        .quadhd_io_num   = GPIO_NUM_NC,
        .max_transfer_sz = 4096,
    };
    esp_err_t err = spi_bus_initialize(BSP_SDSPI_HOST, &buscfg, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "SPI3 init failed (%s)", esp_err_to_name(err));
        return err;
    }
    s_spi_inited = true;

    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot         = BSP_SDSPI_HOST;
    host.max_freq_khz = 10000; /* 10 MHz: rock-solid over SPI3 on Tab5 */

    sdspi_device_config_t slot_cfg = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot_cfg.gpio_cs = BSP_SD_SPI_CS;
    slot_cfg.host_id = BSP_SDSPI_HOST;

    const esp_vfs_fat_sdmmc_mount_config_t mount_cfg = {
        .format_if_mount_failed = false,
        .max_files              = 8,
        .allocation_unit_size   = 16 * 1024,
    };

    err = esp_vfs_fat_sdspi_mount(BSP_SD_MOUNT_POINT, &host, &slot_cfg, &mount_cfg, &s_card);
    if (err != ESP_OK) {
        sd_unmount_hw_locked();
    }
    return err;
}

static void sd_shutdown_handler(void)
{
    if (s_mounted && s_card) {
        esp_vfs_fat_sdcard_unmount(BSP_SD_MOUNT_POINT, s_card);
        s_card    = NULL;
        s_mounted = false;
    }
}

static esp_err_t mount_internal(bool quiet_fail)
{
    ensure_mtx();
    if (xSemaphoreTakeRecursive(s_sd_mtx, pdMS_TO_TICKS(1500)) != pdTRUE) return ESP_ERR_TIMEOUT;

    if (s_mounted) {
        if (s_card && sdmmc_get_status(s_card) == ESP_OK) {
            refresh_stats_locked();
            xSemaphoreGiveRecursive(s_sd_mtx);
            return ESP_OK;
        }
        /* Card dropped offline — clean up before remounting */
        ESP_LOGW(TAG, "SD card handle unresponsive; cleaning up before remount");
        sd_unmount_hw_locked();
    }

    /* Use SDSPI (SPI3_HOST) exclusively so SD card never conflicts with ESP-Hosted SDIO (ESP32-C6).
     * Manage LDO4 directly at 3300 mV (avoiding BSP's 0 mV IO-rail glitch). */
    esp_err_t err = sd_mount_sdspi_once_locked();

    if (err == ESP_OK) {
        s_mounted = true;
        if (!s_shutdown_reg) {
            s_shutdown_reg = true;
            esp_register_shutdown_handler(sd_shutdown_handler);
        }
        hal_sdcard_ensure_default_dirs();
        refresh_stats_locked();
        ESP_LOGI(TAG, "SD card mounted at %s", BSP_SD_MOUNT_POINT);
    } else {
        sd_unmount_hw_locked();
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
    return mount_internal(false);
}

esp_err_t hal_sdcard_unmount(void)
{
    ensure_mtx();
    if (xSemaphoreTakeRecursive(s_sd_mtx, pdMS_TO_TICKS(1500)) != pdTRUE) return ESP_ERR_TIMEOUT;
    if (!s_mounted) {
        xSemaphoreGiveRecursive(s_sd_mtx);
        return ESP_OK;
    }
    sd_unmount_hw_locked();
    refresh_stats_locked();
    ESP_LOGI(TAG, "SD card unmounted");
    xSemaphoreGiveRecursive(s_sd_mtx);
    return ESP_OK;
}

bool hal_sdcard_is_mounted(void)
{
    return s_mounted;
}

bool hal_sdcard_save_dcim_file(const char *prefix, const char *ext,
                               const void *data, size_t len,
                               char *out_fname, size_t fname_sz)
{
    if (out_fname && fname_sz > 0) out_fname[0] = '\0';
    if (!hal_sdcard_is_mounted() || !prefix || !prefix[0] || !ext || !ext[0] || !data || len == 0) {
        return false;
    }

    hal_sdcard_ensure_default_dirs();
    time_t now = 0;
    struct tm tm_now = {0};
    time(&now);
    localtime_r(&now, &tm_now);

    char fname[64], full[160];
    FILE *f = NULL;
    for (int seq = 0; seq < 100; seq++) {
        if (seq == 0) {
            snprintf(fname, sizeof(fname), "%s_%04d%02d%02d_%02d%02d%02d.%s",
                     prefix,
                     tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday,
                     tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec, ext);
        } else {
            snprintf(fname, sizeof(fname), "%s_%04d%02d%02d_%02d%02d%02d_%d.%s",
                     prefix,
                     tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday,
                     tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec, seq, ext);
        }
        snprintf(full, sizeof(full), "%s/%s", G3K_DIR_DCIM, fname);

        int fd = open(full, O_WRONLY | O_CREAT | O_EXCL, 0664);
        if (fd >= 0) {
            f = fdopen(fd, "wb");
            if (!f) {
                close(fd);
                unlink(full);
                return false;
            }
            break;
        }
        if (errno != EEXIST) {
            return false;
        }
    }
    if (!f) return false;

    bool ok = (fwrite(data, 1, len, f) == len) && (ferror(f) == 0);
    if (ok && fflush(f) != 0) ok = false;
    if (ok && fsync(fileno(f)) != 0) ok = false;
    if (fclose(f) != 0) ok = false;

    if (!ok) {
        unlink(full);
        return false;
    }

    if (out_fname && fname_sz > 0) {
        snprintf(out_fname, fname_sz, "%s", fname);
    }
    return true;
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
                esp_err_t st = s_card ? sdmmc_get_status(s_card) : ESP_ERR_INVALID_STATE;
                if (st == ESP_OK) {
                    miss_cnt = 0;
                } else {
                    miss_cnt++;
                    if (miss_cnt >= 2) {
                        ESP_LOGW(TAG, "SD card offline (%s), unmounting for auto-remount", esp_err_to_name(st));
                        sd_unmount_hw_locked();
                        miss_cnt  = 0;
                        refresh_stats_locked();
                    }
                }
                xSemaphoreGiveRecursive(s_sd_mtx);
            }
        } else {
            if (mount_internal(true) == ESP_OK) {
                miss_cnt = 0;
                if (!g3k_state_is_sd_loaded() && g3k_state_load_sd() == ESP_OK) {
                    g3k_state_lock();
                    int saved_br = g3k_state_get()->settings.brightness;
                    g3k_state_unlock();
                    if (hal_power_get_state() == HAL_PWR_AWAKE) {
                        hal_power_apply_brightness(saved_br);
                    }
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
