# Gadget3000 firmware audit

## Storage audit

[Storage side effects in the built-in apps](storage-side-effects.md) covers A18–A27 on `de3dc62`, with [offline reproduction checks](storage_checks.py). Start with the key generation and host record findings.

## Incident reports

- [Quick delete and microSD lockup](quick-delete.md) · 2026-12-31 · High priority · Open

## Firmware review of 2026-12-30

Reviewed [880d4e5](https://github.com/rGnng/Gadget3000/commit/880d4e5781155e1ca325b85b687bb4fd93d4077d) on 2026-12-30. The [previous report](https://github.com/rGnng/Gadget3000/blob/034f4e00f1b278610d8efbc72663c23bc797846c/audit/README.md) covered 12 findings. The original A2–A11 regression cases now pass. **Seven findings remain open** including A1 and A12 from that report and five additional cases from this review.

Start with **A13, A14 and A1**. Each can affect data the user intended to keep. The [offline checks](reproduce.py) reproduce all seven findings.

| Priority | ID | Observed result |
| --- | --- | --- |
| High | A13 | Saving a long filename replaced a different file |
| High | A14 | A legacy task cache sent a mock delete to the wrong list |
| High | A1 | Sync skipped an edit and then deleted it |
| Medium | A15 | Selecting another cell discarded a rejected edit |
| Low | A16 | A valid sheet exceeded the size limit for reopening in sheet mode |
| Low | A17 | One held USB screenshot shortcut issued multiple capture requests |
| Low | A12 | Chained calculations showed inconsistent answers across bases |

## High priority

### A13. File Manager preserves the path but the editor can open or save a different file

[File Manager handoff](../main/apps/app_files.c#L337) · [Navigation queue](../main/ui/ui_shell.c#L1575) · [Open](../main/apps/app_markdown.c#L702) · [Save](../main/apps/app_markdown.c#L896)

The A4 fix preserves the selected name inside File Manager. Two downstream copies can still change the target.

- **Save.** The check created a 127-byte filename ending in `.md` and another with `.txt` appended. The 131-byte name reached the editor intact. The editor stored the full path but shortened its basename to fit `s_cur_fname[128]`. Ordinary Save rebuilt the destination from that basename and replaced the shorter sibling without confirmation. The selected file still contained its original data.
- **Open.** File Manager accepts paths up to 511 bytes. The shell's [pending path](../main/ui/ui_shell.c#L156) and [navigation copy](../main/ui/ui_shell.c#L1483) each hold 255 bytes plus the terminator. With a 259-byte path, the shell queued the existing 255-byte sibling instead.

**Fix and verify.** Carry a checked full path through navigation and use that exact path for ordinary Save. Reserve shortened names for display. Reject unsupported lengths before opening or writing. Exercise both pairs of files through Open and Save, including multibyte names, and verify that the sibling stays unchanged.

### A14. Upgrading with a legacy task cache can put tasks under the wrong list

[Previous cache format](https://github.com/rGnng/Gadget3000/blob/034f4e00f1b278610d8efbc72663c23bc797846c/main/core/caldav.c#L672) · [Cache fallback](../main/core/caldav.c#L815) · [Snapshot](../main/core/caldav.c#L2175) · [Delete](../main/core/caldav.c#L1834)

Older task caches lack the account and list fields added for A5. A device that switched from First to Second before upgrading can have Second in settings and First in the cache if the refresh failed. On startup, the fallback assigns the current settings to the cached rows. Their individual resource paths still point to First.

The check modeled this legacy cache using a task at `/first/id0.ics` with a strong ETag. The snapshot reported a match and displayed Second. The delete worker sent a simulated DELETE for `/first/id0.ics`. A valid ETag only confirms the version of that resource.

**Fix and verify.** Treat a cache without proven ownership as unverified. Block edits until a successful refresh binds the rows to their account and list. Test the upgrade offline and after a failed refresh. No write should be sent until the correct list is loaded.

### A1. Sync can delete an edit with unchanged file size and modification time

[Local scan](../main/core/nextcloud.c#L1525) · [Comparison](../main/core/nextcloud.c#L1998) · [Final deletion check](../main/core/nextcloud.c#L2048)

The check replaced `local` with `draft` and restored the original timestamp to simulate a same-timestamp save. Sync skipped the edit. When the mock server subsequently omitted the file from a complete listing, sync deleted the local copy without uploading it or preserving a conflict copy. A10's folder ETag fix addresses a separate remote update case.

**Fix and verify.** Store a content fingerprint for the last agreed version and check it during scans and before destructive operations. Preserve local data when the fingerprint is unknown. Verify both an equal-length edit and an unchanged file after remote deletion.

## Medium priority

### A15. Changing cells after a validation error loses the pending text

[Commit](../main/apps/app_markdown.c#L482) · [Selection](../main/apps/app_markdown.c#L460) · [Input refresh](../main/apps/app_markdown.c#L390)

The A8 validator correctly rejected a 64-byte value on defocus and initially left it visible. Selecting the next cell then replaced the input with that cell's contents. Save succeeded with the old value in the first cell. The user could no longer correct the rejected input.

**Fix and verify.** Validate before changing selection, or retain a separate pending edit until the user commits or explicitly cancels it. Test a rejected value followed by a tap on another cell, correction and Save.

## Low priority

### A16. Escaping can produce a sheet larger than the editor's detection limit

[Limits](../main/apps/app_markdown.c#L27) · [Escaping](../main/apps/app_markdown.c#L318) · [Open probe](../main/apps/app_markdown.c#L737)

A 32 × 10 sheet with 63 pipe characters per cell serialized to 41,406 bytes. The table parser accepted that output. The file loader only probes files up to 32,768 bytes, so this document reopens as plain text. The bytes remain intact.

**Fix and verify.** Derive the probe size from the maximum escaped cell size plus delimiters and the header separator, or detect tables incrementally. Reopen a maximum-size escaped sheet and compare every cell.

### A17. Holding a screenshot shortcut can capture more than one frame

[USB repeat setup](../main/hal/hal_usb.c#L580) · [Repeat delivery](../main/hal/hal_input.c#L135) · [Shortcut](../main/ui/ui_shell.c#L1129) · [Busy flag](../main/core/screenshot.c#L150)

The USB keyboard schedules repeat for every new key. The check held PrintScreen and Alt+P separately. Each sent a second capture request after 380 ms without a release. The worker rejects requests while busy. Once it finishes, further repeats can save additional images. The test counts requests, so the number of files produced on a device depends on capture timing.

**Fix and verify.** Suppress screenshot chords in the repeat path. Hold each shortcut through multiple worker completions and verify one capture per press. Check that releasing and pressing again takes another screenshot and ordinary text entry still repeats.

### A12. Chained calculations display different answers across bases

[Answer update](../main/apps/app_calc.c#L252) · [Operator chaining](../main/apps/app_calc.c#L270) · [Base previews](../main/apps/app_calc.c#L315)

Entering `5 = + 1 =` displayed decimal `6` and hexadecimal `0x7`. After evaluation stores 6 in `s_ans`, the preview evaluates `Ans+1` again using the updated answer. The binary display uses the same second result.

**Fix and verify.** Pass one evaluated value to all three displays. Check chaining and history recall with expressions that reference `Ans`.

## Regression coverage

The [audit regression suite](../tests/test_audit_fixes.py) and [CalDAV suite](../tests/test_caldav.py) passed on the reviewed revision.

| Original IDs | Verified behavior |
| --- | --- |
| A2–A3 | Cold-start read failures block saves, first-run creation works, failed writes preserve the original and interrupted swaps recover |
| A4 | File Manager preserves distinct long names and rejects oversized joins. A13 covers the subsequent editor handoff |
| A5–A6 | List changes respect busy and failed refresh states, and toggles require matching strong validators. A14 covers legacy cache loading |
| A7 | Same-second captures receive distinct names and failed writes or syncs clean up partial files in the shared helper |
| A8–A9 | Cell validation enforces UTF-8 byte limits and escaped pipes and backslashes round-trip. A15 and A16 cover selection and reopening |
| A10 | A verification walk retrieves a concurrent remote edit after an upload |
| A11 | Local calendar month boundaries work across time zones, daylight-saving transitions and year rollover |

## Reproduction and limits

Run from the repository root with Python 3 and a GNU11-compatible C compiler. The audit script uses existing test fixtures and temporary files. It succeeds when it reproduces the current open findings. Revisit the corresponding assertions when fixing them.

```sh
for test in tests/test_*.py; do python3 "$test" || exit 1; done
python3 audit/reproduce.py
```

The ESP32-P4 build passed with ESP-IDF 5.5.6. The firmware occupied `0x6d47e0` bytes of the `0x800000`-byte partition, leaving 15% free. The build emitted warnings including deprecated LVGL calls. After the build fetched LVGL, `tests/elf_config/run.sh` passed. The screenshot check compared the tiled and scalar RGB conversions across a simulated 1280 × 720 frame.

This review focused on the pulled changes and previous findings. The checks exercised selected firmware paths with mocked HTTP, input and storage operations. They did not use a physical Tab5, a live server, a camera or an actual power interruption. On-device timing and PNG encoding were not verified.
