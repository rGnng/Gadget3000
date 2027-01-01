#include "hal/hal_sdcard.h"
#include "hal/hal_power.h"
#include "apps/app_elf.h"
#include "core/sys_state.h"
#include "core/fonts.h"
#include "core/theme.h"
#include "ui/ui_shell.h"
#include "app_config.h"

#include <dirent.h>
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
#include "esp_rom_sys.h"
#include "esp_system.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "esp_timer.h"
#include "esp_log.h"

static const char               *TAG           = "hal_sdcard";
static volatile bool             s_mounted     = false;
static volatile bool             s_unmounting  = false;
static volatile int              s_io_active   = 0;
static portMUX_TYPE              s_io_mux      = portMUX_INITIALIZER_UNLOCKED;
static bool                      s_mon_started = false;
static bool                      s_spi_inited  = false;
static bool                      s_shutdown_reg = false;
static sdmmc_card_t             *s_card        = NULL;
static esp_ldo_channel_handle_t  s_ldo4        = NULL;
static SemaphoreHandle_t         s_sd_mtx      = NULL;
static SemaphoreHandle_t         s_op_mtx      = NULL;

bool hal_sdcard_io_begin(void)
{
    bool ok = false;
    portENTER_CRITICAL(&s_io_mux);
    if (s_mounted && !s_unmounting) {
        s_io_active++;
        ok = true;
    }
    portEXIT_CRITICAL(&s_io_mux);
    return ok;
}

void hal_sdcard_io_end(void)
{
    portENTER_CRITICAL(&s_io_mux);
    if (s_io_active > 0) s_io_active--;
    portEXIT_CRITICAL(&s_io_mux);
}

static void sd_drain_active_io(uint32_t timeout_ms)
{
    portENTER_CRITICAL(&s_io_mux);
    s_unmounting = true;
    s_mounted    = false;
    portEXIT_CRITICAL(&s_io_mux);

    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000LL;
    while (1) {
        portENTER_CRITICAL(&s_io_mux);
        int active = s_io_active;
        portEXIT_CRITICAL(&s_io_mux);
        if (active == 0) break;
        if (esp_timer_get_time() >= deadline) {
            ESP_LOGW(TAG, "SD unmount drain timed out with %d active I/O guard(s)", active);
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

static void ensure_mtx(void)
{
    if (!s_sd_mtx) s_sd_mtx = xSemaphoreCreateRecursiveMutex();
    if (!s_op_mtx) s_op_mtx = xSemaphoreCreateMutex();
}

bool hal_sdcard_op_lock(uint32_t timeout_ms)
{
    ensure_mtx();
    if (!s_op_mtx) return true;
    TickType_t ticks = (timeout_ms == UINT32_MAX) ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
    return xSemaphoreTake(s_op_mtx, ticks) == pdTRUE;
}

void hal_sdcard_op_unlock(void)
{
    if (s_op_mtx) xSemaphoreGive(s_op_mtx);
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
    sd_drain_active_io(3000);
    if (s_card) {
        esp_vfs_fat_sdcard_unmount(BSP_SD_MOUNT_POINT, s_card);
        s_card = NULL;
    }
    if (s_spi_inited) {
        spi_bus_free(BSP_SDSPI_HOST);
        s_spi_inited = false;
    }
    portENTER_CRITICAL(&s_io_mux);
    s_unmounting = false;
    portEXIT_CRITICAL(&s_io_mux);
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
    /* Pull up SPI data/CS lines as well as unused SD DAT1/DAT2 per SD SPI spec */
    static const gpio_num_t k_pu_pins[] = {
        BSP_SD_SPI_MISO,
        BSP_SD_SPI_MOSI,
        BSP_SD_SPI_CS,
        BSP_SD_D1,
        BSP_SD_D2,
    };
    for (size_t i = 0; i < sizeof(k_pu_pins) / sizeof(k_pu_pins[0]); i++) {
        gpio_set_pull_mode(k_pu_pins[i], GPIO_PULLUP_ONLY);
    }
}

/* Clock out 160 dummy cycles with CS=HIGH, MOSI=HIGH (~100 kHz) before SPI init
 * to flush any interrupted read/write shift state on the microSD card. */
static void sd_bus_flush_clocks(void)
{
    gpio_config_t out_cfg = {
        .pin_bit_mask = (1ULL << BSP_SD_SPI_CLK) | (1ULL << BSP_SD_SPI_MOSI) | (1ULL << BSP_SD_SPI_CS),
        .mode         = GPIO_MODE_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&out_cfg);

    gpio_config_t in_cfg = {
        .pin_bit_mask = (1ULL << BSP_SD_SPI_MISO) | (1ULL << BSP_SD_D1) | (1ULL << BSP_SD_D2),
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&in_cfg);

    gpio_set_level(BSP_SD_SPI_CS, 1);
    gpio_set_level(BSP_SD_SPI_MOSI, 1);
    gpio_set_level(BSP_SD_SPI_CLK, 0);
    esp_rom_delay_us(10);

    for (int i = 0; i < 160; i++) {
        gpio_set_level(BSP_SD_SPI_CLK, 1);
        esp_rom_delay_us(5);
        gpio_set_level(BSP_SD_SPI_CLK, 0);
        esp_rom_delay_us(5);
    }
}

/* Probe card health strictly through FATFS VFS (serialized by FF_FS_REENTRANT).
 * Never inject raw sdmmc_get_status() onto SPI3 while other tasks do file I/O. */
static bool sd_probe_vfs_ok(int *out_errno)
{
    /* Never interleave health probing while another task is actively doing SD file I/O */
    if (!hal_sdcard_op_lock(0)) {
        if (out_errno) *out_errno = 0;
        return true;
    }

    errno = 0;
    DIR *d = opendir(BSP_SD_MOUNT_POINT);
    if (!d) {
        int err = errno;
        hal_sdcard_op_unlock();
        if (out_errno) *out_errno = err;
        return (err == EMFILE || err == ENFILE || err == ENOMEM);
    }
    (void)readdir(d);
    closedir(d);

    /* Touch a second directory/file outside FATFS's 1-sector cache so physical
     * card removal triggers a real disk_read() under FATFS's volume lock. */
    struct stat st;
    errno = 0;
    if (stat(G3K_CONFIG_PATH, &st) != 0) {
        int err = errno;
        if (err != ENOENT && err != ENOTDIR && err != EMFILE && err != ENFILE && err != ENOMEM) {
            hal_sdcard_op_unlock();
            if (out_errno) *out_errno = err;
            return false;
        }
    }
    hal_sdcard_op_unlock();
    if (out_errno) *out_errno = 0;
    return true;
}

static esp_err_t sd_mount_sdspi_once_locked(uint32_t max_freq_khz)
{
    sd_ensure_ldo_on();
    sd_bus_flush_clocks();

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
    /* Re-apply pull-ups after spi_bus_initialize() configures IO mux/matrix */
    sd_set_pins_pullup();

    sdmmc_host_t host       = SDSPI_HOST_DEFAULT();
    host.slot               = BSP_SDSPI_HOST;
    host.max_freq_khz       = (int)max_freq_khz;
    host.command_timeout_ms = 2000;

    sdspi_device_config_t slot_cfg = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot_cfg.gpio_cs       = BSP_SD_SPI_CS;
    slot_cfg.host_id       = BSP_SDSPI_HOST;
    slot_cfg.wait_for_miso = 127; /* Max 127 ms MISO busy wait for NAND write/GC spikes */

    const esp_vfs_fat_sdmmc_mount_config_t mount_cfg = {
        .format_if_mount_failed = false,
        .max_files              = 16,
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

static uint32_t s_mount_attempt = 0;

static esp_err_t mount_internal(bool quiet_fail)
{
    ensure_mtx();
    if (xSemaphoreTakeRecursive(s_sd_mtx, pdMS_TO_TICKS(1500)) != pdTRUE) return ESP_ERR_TIMEOUT;

    if (s_mounted) {
        if (s_card && sd_probe_vfs_ok(NULL)) {
            refresh_stats_locked();
            xSemaphoreGiveRecursive(s_sd_mtx);
            return ESP_OK;
        }
        /* Card dropped offline — clean up before remounting */
        ESP_LOGW(TAG, "SD card handle unresponsive; cleaning up before remount");
        sd_unmount_hw_locked();
    }

    /* Use SDSPI (SPI3_HOST) exclusively so SD card never conflicts with ESP-Hosted SDIO (ESP32-C6).
     * Alternate 10 MHz / 4 MHz across retry attempts to tolerate marginal cards. */
    uint32_t freq_khz = (s_mount_attempt++ & 1U) ? 4000 : 10000;
    esp_err_t err = sd_mount_sdspi_once_locked(freq_khz);

    if (err == ESP_OK) {
        s_mount_attempt = 0;
        portENTER_CRITICAL(&s_io_mux);
        s_unmounting = false;
        s_mounted    = true;
        portEXIT_CRITICAL(&s_io_mux);
        if (!s_shutdown_reg) {
            s_shutdown_reg = true;
            esp_register_shutdown_handler(sd_shutdown_handler);
        }
        hal_sdcard_ensure_default_dirs();
        refresh_stats_locked();
        ESP_LOGI(TAG, "SD card mounted at %s (%lu kHz)", BSP_SD_MOUNT_POINT, (unsigned long)freq_khz);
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
    if (!prefix || !prefix[0] || !ext || !ext[0] || !data || len == 0) {
        return false;
    }
    if (!hal_sdcard_io_begin()) {
        return false;
    }
    if (!hal_sdcard_op_lock(5000)) {
        hal_sdcard_io_end();
        return false;
    }

    /* Only ensure the DCIM target directory; never touch SSH keys during screenshot saves */
    mkdir(G3K_DIR_CONFIG, 0775);
    mkdir(G3K_DIR_DCIM, 0775);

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
                hal_sdcard_op_unlock();
                hal_sdcard_io_end();
                return false;
            }
            break;
        }
        if (errno != EEXIST) {
            hal_sdcard_op_unlock();
            hal_sdcard_io_end();
            return false;
        }
    }
    if (!f) {
        hal_sdcard_op_unlock();
        hal_sdcard_io_end();
        return false;
    }

    bool ok = (fwrite(data, 1, len, f) == len) && (ferror(f) == 0);
    if (ok && fflush(f) != 0) ok = false;
    if (ok && fsync(fileno(f)) != 0) ok = false;
    if (fclose(f) != 0) ok = false;

    if (!ok) {
        unlink(full);
        hal_sdcard_op_unlock();
        hal_sdcard_io_end();
        return false;
    }

    if (out_fname && fname_sz > 0) {
        snprintf(out_fname, fname_sz, "%s", fname);
    }
    hal_sdcard_op_unlock();
    hal_sdcard_io_end();
    return true;
}

/* Background health monitor: detects card removal/dropout and automatically remounts */
static void sdcard_monitor_task(void *arg)
{
    (void)arg;
    int miss_cnt = 0;
    int retry_backoff_ms = 2500;

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(s_mounted ? 5000 : retry_backoff_ms));
        if (hal_power_get_state() == HAL_PWR_SLEEP) {
            continue;
        }
        ensure_mtx();

        if (s_mounted) {
            if (app_elf_is_running()) {
                continue;
            }
            int perr = 0;
            if (sd_probe_vfs_ok(&perr)) {
                miss_cnt = 0;
            } else {
                miss_cnt++;
                ESP_LOGW(TAG, "SD VFS probe error (errno=%d, miss=%d/3)", perr, miss_cnt);
                if (miss_cnt >= 3) {
                    if (xSemaphoreTakeRecursive(s_sd_mtx, pdMS_TO_TICKS(1000)) == pdTRUE) {
                        ESP_LOGW(TAG, "SD card offline (errno=%d), draining active I/O before unmount", perr);
                        sd_unmount_hw_locked();
                        miss_cnt = 0;
                        retry_backoff_ms = 2500;
                        refresh_stats_locked();
                        xSemaphoreGiveRecursive(s_sd_mtx);
                    }
                }
            }
        } else {
            if (mount_internal(true) == ESP_OK) {
                miss_cnt = 0;
                retry_backoff_ms = 2500;
                if (!g3k_state_is_sd_loaded() && g3k_state_load_sd() == ESP_OK) {
                    g3k_state_lock();
                    int saved_br = g3k_state_get()->settings.brightness;
                    g3k_state_unlock();
                    if (hal_power_get_state() == HAL_PWR_AWAKE) {
                        hal_power_apply_brightness(saved_br);
                    }
                } else if (g3k_state_is_sd_loaded()) {
                    g3k_state_flush_sd();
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
            } else {
                if (retry_backoff_ms < 10000) {
                    retry_backoff_ms *= 2;
                    if (retry_backoff_ms > 10000) retry_backoff_ms = 10000;
                }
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

bool hal_sdcard_write_file_atomic(const char *path, const void *data, size_t len)
{
    if (!path || !path[0] || (!data && len > 0)) return false;
    if (!hal_sdcard_io_begin()) return false;
    if (!hal_sdcard_op_lock(5000)) {
        hal_sdcard_io_end();
        return false;
    }

    char tmp[320];
    int fd = -1;
    for (int seq = 0; seq < 100; seq++) {
        int n = snprintf(tmp, sizeof(tmp), "%s.g3k_tmp%d", path, seq);
        if (n < 0 || (size_t)n >= sizeof(tmp)) {
            hal_sdcard_op_unlock();
            hal_sdcard_io_end();
            return false;
        }
        fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL, 0664);
        if (fd >= 0) break;
        if (errno != EEXIST) {
            hal_sdcard_op_unlock();
            hal_sdcard_io_end();
            return false;
        }
    }
    if (fd < 0) {
        hal_sdcard_op_unlock();
        hal_sdcard_io_end();
        return false;
    }

    FILE *fp = fdopen(fd, "wb");
    if (!fp) {
        close(fd);
        unlink(tmp);
        hal_sdcard_op_unlock();
        hal_sdcard_io_end();
        return false;
    }

    bool ok = (len == 0 || fwrite(data, 1, len, fp) == len) &&
              (ferror(fp) == 0) && (fflush(fp) == 0) && (fsync(fileno(fp)) == 0);
    if (fclose(fp) != 0) ok = false;
    if (!ok) {
        unlink(tmp);
        hal_sdcard_op_unlock();
        hal_sdcard_io_end();
        return false;
    }

    struct stat st;
    errno = 0;
    bool had_orig = (stat(path, &st) == 0);
    if (!had_orig && errno != ENOENT) {
        unlink(tmp);
        hal_sdcard_op_unlock();
        hal_sdcard_io_end();
        return false;
    }

    char bak[320] = "";
    bool backed = false;
    if (had_orig) {
        for (int seq = 0; seq < 100; seq++) {
            int n = snprintf(bak, sizeof(bak), "%s.g3k_bak%d", path, seq);
            if (n < 0 || (size_t)n >= sizeof(bak)) { bak[0] = '\0'; break; }
            struct stat bst;
            if (stat(bak, &bst) != 0 && errno == ENOENT) break;
            bak[0] = '\0';
        }
        if (!bak[0] || rename(path, bak) != 0) {
            unlink(tmp);
            hal_sdcard_op_unlock();
            hal_sdcard_io_end();
            return false;
        }
        backed = true;
    }

    if (rename(tmp, path) != 0) {
        if (backed && rename(bak, path) == 0) {
            unlink(tmp);
        }
        hal_sdcard_op_unlock();
        hal_sdcard_io_end();
        return false;
    }

    if (backed) unlink(bak);
    hal_sdcard_op_unlock();
    hal_sdcard_io_end();
    return true;
}
