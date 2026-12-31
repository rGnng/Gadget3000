# Storage side effects in the built-in apps

Reviewed [de3dc62](https://github.com/rGnng/Gadget3000/commit/de3dc62e6930625e508f3c05f11757efac12a80c) on 2026-12-31. All ten findings are open. A18 expands the [quick-delete investigation](quick-delete.md). A19–A27 cover additional failure modes and one sync policy decision.

**Start with A18 and A20.** A transient read failure can trigger a new keypair or discard unrelated host records. A19 and A22 also reproduced loss of existing files. A23 deserves a separate decision about which device data belongs in Nextcloud.

| ID | Priority | Trigger | Observed effect |
| --- | --- | --- | --- |
| [A18](#a18) | High | Directory setup during ordinary use | Six failed probes led to a key generation request |
| [A19](#a19) | High | Send a line after a history read failure | Replaced previous command history |
| [A20](#a20) | High | Record an SSH host after a read or allocation failure | Discarded other host records |
| [A21](#a21) | High | Discover 17 calendars with the last one selected | Requested a settings save for the first ToDo list |
| [A22](#a22) | High | Save a document or install a download | Consumed pre-existing temporary and backup files |
| [A23](#a23) | Review | Sync the Gadget3000 folder | Included settings and command histories |
| [A24](#a24) | Medium | A persistent settings save failure | Kept scheduling retries without a new edit |
| [A25](#a25) | Medium | Short write while refreshing cached data | Lost the last good offline copy |
| [A26](#a26) | Low | Reuse a serial log timestamp | Truncated an earlier session |
| [A27](#a27) | Medium | Wi-Fi rejects a candidate configuration | Already requested persistence and changed saved profiles |

## Reproduction and limits

Run `python3 audit/storage_checks.py` at the repository root with Python 3 and a host C compiler. The [checks](storage_checks.py) compile selected firmware functions or their file-handling sections with temporary files, simulated failures and the existing host test fixtures. They assert the **current faulty behavior**. Reverse those assertions when converting them to regression tests.

No real keys, user files, network accounts, radio or physical card were used. The tests establish the listed software effects under controlled conditions. The original device log cannot establish which task first lost SPI communication. These results do not establish a cause for the CRC failure. The review covers built-in firmware and excludes ELF apps and the disabled web portal.

## A18

### Directory setup can generate SSH keys

[Directory setup](../main/hal/hal_sdcard.c#L48) calls [SSH initialization](../main/core/ssh_key.c#L118). The helper makes ten directory creation attempts across both functions, then tests up to six paths. A missing file, an unreadable file and a file of 16 bytes or less all fail [the same predicate](../main/core/ssh_key.c#L27). When every probe fails, generation runs. The writer opens the private key and then the public key in truncating mode. Recovery between the checks and writes could replace an existing file or leave a mismatched pair.

| Entry point | Path to key setup |
| --- | --- |
| Mount and automatic remount | [Successful mount](../main/hal/hal_sdcard.c#L288) |
| Open File Manager or regain SD access with it open | [Create](../main/apps/app_files.c#L1868) and [storage poll](../main/apps/app_files.c#L1847) |
| Save Markdown or a table | [Document writer](../main/apps/app_markdown.c#L933), before validating the complete destination |
| Start serial logging or save a sent command | [Session log](../main/apps/app_serial.c#L220) and [serial history](../main/apps/app_serial.c#L527) |
| Save SSH or Telnet line history | [Shared terminal history](../main/apps/app_ssh.c#L1767) |
| Save a screenshot, camera, stream or KVM frame | [Shared capture writer](../main/hal/hal_sdcard.c#L337) |

The [public key viewer](../main/ui/ui_launcher.c#L1696) and [serial key diagnostic](../main/hal/hal_launcher.c#L336) also reach key generation through [lookup functions](../main/core/ssh_key.c#L144). The test forced six I/O errors and stopped at the generator boundary. It observed one request. Actual key replacement remains a risk inferred from the writer.

**Fix.** Separate directory creation, lookup and explicit key provisioning. Let each writer create only its parent directories. Abort provisioning on any unexpected read error or existing key material. Use exclusive creation and handle partial pairs without replacing either file. Verify that ordinary actions never invoke the generator, even when no key exists.

## A19

### A failed history load becomes an empty history

[Serial](../main/apps/app_serial.c#L500) and [SSH/Telnet](../main/apps/app_ssh.c#L1742) mark history loaded before checking the mount or opening the file. Neither checks for a read error after the line loop. Both rewrite the entire file before [serial transmission](../main/apps/app_serial.c#L1393) or [terminal queuing](../main/apps/app_ssh.c#L2821) succeeds.

One failed read-only open followed by a successful save reduced three expected entries to the newest one. Replacing the file externally and sending another line also lost the external update. The loaded flags persist across app sessions.

**Fix.** Distinguish missing, unavailable and fully loaded histories. Keep pending commands separate until a clean read. Recheck for external edits, merge and replace through a checked temporary file. Verify transient failures, short reads, concurrent sync and app reopen.

## A20

### A connection can replace unrelated entries in known_hosts

[Recording the host](../main/apps/app_ssh.c#L2289) reads the [existing file](../main/apps/app_ssh.c#L1622) into a bounded buffer. An open failure, a failed line allocation or an incomplete read can leave the buffer empty or partial. The [replacement step](../main/apps/app_ssh.c#L1658) still runs. It also silently skips records that exceed the output budget.

With two synthetic records, either a failed open or a failed line allocation left only the new record and removed the backup. The test exercised the local update after record formatting.

**Fix.** Permit a new file only after confirmed absence. Require a complete read, enough space and an unchanged source before replacement. Keep the prior file on every failure. Test oversized input and verify all unrelated records survive.

## A21

### Calendar discovery can change the ToDo destination

When the list cache is empty, [Calendar event refresh](../main/core/caldav.c#L1259) calls shared discovery. The [parser](../main/core/caldav.c#L976) stops at [16 collections](../main/core/caldav.h#L12). If the saved list is absent from that subset, [discovery persists the first task list](../main/core/caldav.c#L1028). [Task creation](../main/core/caldav.c#L1793) uses that stored destination.

A synthetic response contained 17 valid task lists including the selected list at position 17. Discovery changed the setting to list 1 and requested a save. No task was sent.

**Fix.** Keep event discovery independent of task settings. Auto-select only on first use with no prior selection and complete discovery. Retain an unresolved selection and require an explicit choice before writing. Test the same lists in different orders.

## A22

### Fixed staging names can consume neighboring files

[Markdown Save](../main/apps/app_markdown.c#L989) opens the destination plus `.tmp` for writing and [removes an existing backup](../main/apps/app_markdown.c#L1041) before moving the original. [Nextcloud download](../main/core/nextcloud.c#L1176) and [installation](../main/core/nextcloud.c#L1124) use `.nc.tmp` and `.nc.bak` similarly.

The test pre-created both siblings with independent contents. Each successful operation installed the desired file and lost both siblings. They could be manual backups or recovery files. Similar fixed names occur in [settings](../main/core/sd_config.c#L601) and [serial fetch](../main/hal/hal_launcher.c#L210). Those two paths were inspected only.

**Fix.** Reserve unique staging files with exclusive creation. Never remove an unowned backup. Preserve recovery files when rollback fails. Test with pre-existing siblings and failed writes, renames and restores.

## A23

### Settings and command histories participate in ordinary sync

[Editor zoom](../main/ui/ui_editor.c#L1258) is one example of a UI preference that queues [a whole-state save](../main/core/sys_state.c#L296). The [serializer](../main/core/sd_config.c#L537) includes Wi-Fi, Nextcloud and SSH profile passwords. [Saving the configuration](../main/core/sd_config.c#L668) marks local sync dirty. The [sync filter](../main/core/nextcloud.c#L672) excludes private key filenames but admits `config.json`, `serial_history.txt` and `ssh_history.txt`.

A full mocked sync sent synthetic contents for each file. Actual transfers depend on the configured sync settings and detected changes. The [documented folder-wide sync](../README.md#L23) makes this a policy decision. No actual disclosure was observed. A downloaded settings file can also diverge from RAM because [startup](../main/main.c#L68) and [late load](../main/hal/hal_sdcard.c#L429) load the configuration, while normal sync does not refresh it.

**Recommendation.** Make sensitive device state local by default and offer a separate opt-in export. Apply exclusions in both directions and migrate existing sync records without interpreting an exclusion as a deletion. Test both upload and download paths with dummy files.

## A24

### One failed settings save keeps rescheduling itself

The [save worker](../main/core/sys_state.c#L253) notifies itself whenever the requested and saved sequence numbers differ. A failed save leaves them different even with no new edits. A simulated clock recorded five failed attempts in 1,750 ms of debounce waits, with a sixth queued. Actual timing includes storage latency. The [mount check](../main/core/sd_config.c#L450) prevents disk access once offline, but the worker can continue waking.

**Fix.** Keep the pending revision, pause until storage is available and back off on persistent errors. Verify that recovery writes the newest revision once and reports a failed flush.

## A25

### Background refresh can destroy the last usable cache

[ToDo](../main/core/caldav.c#L739), [Calendar](../main/core/caldav.c#L779) and [Weather](../main/apps/app_weather.c#L327) truncate the live cache and ignore write and close results. A two-byte write left a two-byte fragment in each file. This affects offline availability. Server records were outside the test.

**Fix.** Check serialization, write, flush, sync and close before replacing the old cache. Verify the previous snapshot remains readable after a partial write and restart.

## A26

### Serial log names depend on wall-clock uniqueness

[Starting a session](../main/apps/app_serial.c#L216) opens a millisecond timestamp filename in truncating mode. Reusing a pre-existing timestamp erased the earlier session at open. The test forced a collision. Its frequency on a device is unknown.

**Fix.** Use the [capture writer's exclusive-create approach](../main/hal/hal_sdcard.c#L344) with a bounded suffix and distinguish a collision from an I/O failure.

## A27

### A failed Wi-Fi attempt can change saved profiles

[Connect](../main/hal/hal_wifi.c#L117) updates the [saved network list](../main/core/sys_state.c#L333) and requests [NVS and SD persistence](../main/core/sys_state.c#L419) before checking driver readiness or applying the configuration. A simulated configuration rejection left the candidate value in place. At capacity a rejected new network also evicted the oldest saved profile. The check captured save requests without writing flash.

**Fix.** Hold the candidate separately until a successful connection, or provide an explicit save-without-connecting action. Test failed configuration, failed association and a full profile list. Keep the prior working profile and recovery settings intact.
