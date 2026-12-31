# Quick delete and microSD lockup

**High priority · Open** · Reviewed [6f11ea5](https://github.com/rGnng/Gadget3000/commit/6f11ea5c4683ad9f596884ec51d73c8866237158) on 2026-12-31 with ESP-IDF 5.5.6.

File Manager can delete an image while its preview still has the file open. A host test reproduced a failed read on the next cluster. **Fix this race first.** The device also reported invalid SPI responses, a CRC failure and repeated initialization timeouts. The trace lacks the failing filename, task and command, so the cause of the persistent card failure remains open.

## Incident timeline

The supplied log spans a restart. The table uses device uptime after reconnection. The ESP32-C6 SDIO initialization messages concern the wireless coprocessor. The microSD card uses SPI3.

| Uptime | Observation |
| --- | --- |
| 17.015 s | The shell switched to File Manager. Several screenshot saves followed. |
| 28.792 s | Nextcloud detected local deletions and scheduled a three-way sync. Individual delete times are unknown. |
| 31.230 s | Sector reads returned `0x108` (invalid response) and the status request timed out with `0x107`. Sync reported one failure and zero propagated deletions. |
| 32.549 s | The first SD health probe failed with `EIO`. |
| 35.437 s | The SPI host reported a data CRC mismatch and `0x109`. Nextcloud aborted its local scan. |
| 37.550–38.140 s | The second probe failed. SSH key and screenshot writes failed while the mount flag still reported online. |
| 42.551 s | The third probe failed. The monitor marked storage offline, about 11.3 seconds after the first read error. |
| 48.497–110.221 s | Repeated attempts to initialize the card timed out during operating-condition negotiation, before FAT mounting. The trace ends during another retry. |

[ESP-IDF error codes](https://docs.espressif.com/projects/esp-idf/en/v5.5.6/esp32p4/api-reference/error-codes.html) · [SD monitor](../main/hal/hal_sdcard.c#L392) · [Sync pre-check](../main/core/nextcloud.c#L2190)

## Findings

### Open-file deletion can interrupt a preview

The [image worker](../main/apps/app_files.c#L1294) opens the selected file, reads it and closes it before decoding. The [delete handler](../main/apps/app_files.c#L483) can call `unlink()` during this interval. It refreshes the directory and requests another preview after deletion. [Cancellation](../main/apps/app_files.c#L1358) discards queued work and suppresses publication of stale results. An active read can continue.

The reviewed build has `CONFIG_FATFS_FS_LOCK=0`. FatFS serializes individual calls with a volume mutex, but a file can remain open between calls. [Espressif documents](https://docs.espressif.com/projects/esp-idf/en/v5.5.6/esp32p4/api-reference/storage/fatfs.html) that unlinking an open file with locking disabled has undefined behavior and can corrupt the filesystem. Other readers, including sync, can also hold a file open.

### A held key can confirm deletion and generate more work

[Delete opens the dialog](../main/apps/app_files.c#L1801) and [Delete also confirms it](../main/apps/app_files.c#L580). The [keyboard repeat path](../main/hal/hal_input.c#L135) delivers the same key event as a fresh press. A held key can therefore open and confirm successive dialogs. The log contains no key events to establish whether this happened.

Every successful deletion triggers a [directory rescan](../main/apps/app_files.c#L1639), file metadata lookups and immediate preview work. Deletions under the synced root and [screenshot saves](../main/core/screenshot.c#L258) both mark sync dirty. Nextcloud already coalesces local changes for four seconds. The timestamps establish overlapping workloads, without identifying the task that issued the first failed read.

### Recovery continues I/O and can tear down an active bus

The [monitor](../main/hal/hal_sdcard.c#L392) waits for three failed probes at five-second intervals. It then clears the mount flag, sleeps 100 ms and unmounts. The mount mutex does not track active application handles. A fixed delay cannot guarantee that all users have closed their files before [SPI teardown](../main/hal/hal_sdcard.c#L98). ESP-IDF requires coordination between [SPI transactions and driver teardown](https://docs.espressif.com/projects/esp-idf/en/v5.5.6/esp32p4/api-reference/peripherals/sdspi_host.html).

Each [screenshot save](../main/hal/hal_sdcard.c#L337) also checks the default directories and SSH keys. The [key existence checks](../main/core/ssh_key.c#L118) can treat failed reads as missing keys. This explains the extra write attempts during storage failure.

[Mount retries](../main/hal/hal_sdcard.c#L276) alternate 10 and 4 MHz limits and flush the SPI lines. On the [published Tab5 schematic, page 2](https://m5stack-doc.oss-cn-shenzhen.aliyuncs.com/1132/Tab5_Schematics_PDF.pdf#page=2), socket J2 pin 4 connects to the shared `SOC_3.3V` rail. Releasing LDO4 alone cannot be relied on to power-cycle the card. The log does not distinguish card firmware, supply, signal integrity or an interrupted transfer.

## Offline reproduction

[quick_delete.c](quick_delete.c) uses the ESP-IDF FatFS sources, a 16 MiB RAM disk and a single thread to force the call order. It writes a 64 KiB file, opens it for reading, reads one 4 KiB cluster, attempts deletion and reads the next cluster. No physical disk, SPI driver, network or UI is involved.

Run from the repository root with a host C compiler, `IDF_PATH` pointing to ESP-IDF 5.5.6 and a generated `build/config/sdkconfig.h`. Set `BUILD_DIR` for a different build directory. Only the temporary configuration changes.

```bash
(
    set -eu
    src="${IDF_PATH:?Set IDF_PATH}/components/fatfs/src"
    config="${BUILD_DIR:-build}/config/sdkconfig.h"
    tmp=$(mktemp -d)
    trap 'rm -rf "$tmp"' EXIT
    mkdir "$tmp/freertos"
    touch "$tmp/freertos/FreeRTOS.h" "$tmp/freertos/semphr.h"
    for locks in 0 32; do
        sed "s/^#define CONFIG_FATFS_FS_LOCK .*/#define CONFIG_FATFS_FS_LOCK $locks/" \
            "$config" > "$tmp/sdkconfig.h"
        grep -qx "#define CONFIG_FATFS_FS_LOCK $locks" "$tmp/sdkconfig.h"
        cc -std=gnu11 -I"$tmp" -I"$src" audit/quick_delete.c \
            "$src/ff.c" "$src/ffunicode.c" -o "$tmp/check"
        "$tmp/check"
    done
)
```

| File lock slots | Unlink during read | Next read | Delete after close |
| --- | --- | --- | --- |
| 0 | `FR_OK` | `FR_INT_ERR`, 0 bytes | Already deleted |
| 32 | `FR_LOCKED` | `FR_OK`, 4,096 correct bytes | `FR_OK` |

The test demonstrates one failure mode in FatFS. It cannot reproduce the SPI CRC or initialization errors.

## Proposed fixes and verification

1. **Protect open files.** Set `CONFIG_FATFS_FS_LOCK=32` in the defaults, verify the effective build configuration and check the slot count against peak open files and directories. Cancel pending previews before deletion. Defer the operation until the active reader closes its handle. Keep the exact confirmed target and prevent new previews of it until completion. Never wait under the LVGL lock for a worker that needs that lock. Handle a busy target without reporting success or notifying sync.
2. **Require a deliberate confirmation.** Ignore repeat events for destructive actions until release. Preserve a second distinct Delete press and the Y shortcut. Test held keys on both built-in and USB keyboards. A single hold must never delete a file.
3. **Reduce work per deletion.** Update the visible list after success, schedule the existing debounced preview and reconcile the directory after a burst. Check cursor position, directory limits and external changes. Preserve Nextcloud's existing deletion safeguards.
4. **Contain I/O failure.** On a confirmed media fault, suspend new SD work, stop sync propagation and drain active handles before unmounting. Keep key generation out of screenshot saves and distinguish missing keys from I/O errors. Bound recovery attempts, surface an offline state and never format automatically.
5. **Isolate the transport failure on a Tab5.** Use expendable data and a test sync account. Log the first failing operation, task, sector count, SPI frequency and open readers. Repeat rapid image deletion with previews, sync and screenshots enabled separately and together. Compare fixed 4 MHz and 10 MHz on two cards. Check survivor contents and remote state after each run. Record whether a clean remount, restart or full power cycle restores access.

The preliminary implementation estimate is **360–630 changed lines plus regression tests**. The largest uncertainty is coordinating active SD users during recovery. This report records the investigation only. Firmware changes and physical-device verification remain outstanding.
