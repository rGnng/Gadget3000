# Gadget3000 firmware audit

Reviewed [a63ddd6](https://github.com/rGnng/Gadget3000/commit/a63ddd6f8127ec777a535164001faf1f804b8a4d) on 2026-12-29. The ESP32-P4 build and all four existing host tests passed. The additional [offline checks](reproduce.py) reproduced **12 defects** in the reviewed code paths.

Start with **A1–A4**. They can remove an unsynced edit, replace a valid configuration, or target a different file than the user selected. The next priorities are task ownership and conditional writes (A5–A6) and preserving camera captures (A7).

| Priority | Findings | Impact |
| --- | --- | --- |
| High | A1–A7 | Potential loss of files, settings, tasks or captures |
| Medium | A8–A11 | Corrupted cells, missed sync updates or missing events |
| Low | A12 | Contradictory calculator readouts |

## High priority

### A1. Sync can delete a local edit with an unchanged timestamp and length

[Local scan](../main/core/nextcloud.c#L1525) · [Remote comparison](../main/core/nextcloud.c#L1858) · [Deletion decision](../main/core/nextcloud.c#L1998) · [Final check](../main/core/nextcloud.c#L2048)

The cache uses file size and modification time as proof that content is unchanged. FAT timestamps have two-second resolution. The host check simulated a collision by changing `local` to `draft` and restoring the original timestamp. A full sync skipped the upload. After the mock server omitted the file from a complete listing, sync removed the edited file without uploading it or saving a conflict copy.

**Fix and verify.** Record a content fingerprint with the last agreed version. Recheck it before replacing or deleting local data and account for same-size saves in the initial scan. Treat unknown fingerprints conservatively. With the same fixture, the edit should upload or survive in a recoverable copy. Also check the unchanged-file deletion case.

### A2. A transient configuration read error can trigger a first-run reset

[Configuration open](../main/core/sd_config.c#L78) · [First-run handling](../main/core/sys_state.c#L233) · [Boot](../main/main.c#L64)

Every failed `fopen` returns `ESP_ERR_NOT_FOUND`. The state loader interprets that result as permission to create `config.json` from current state. In the check, a single injected `EIO` on read followed by a working write replaced the existing JSON with the default fixture and returned success.

**Fix and verify.** Enter first-run setup only on confirmed `ENOENT`. Propagate other failures and defer automatic saves until the card can be read. Test `EIO`, exhausted file handles and a genuinely missing file separately.

### A3. Saving settings can discard the last good configuration

[Temporary write and replacement](../main/core/sd_config.c#L507) · [Existing rollback pattern](../main/apps/app_markdown.c#L881)

Only the initial `fwrite` count is checked. The newline, flush, sync and close can fail. A simulated failed `fsync` still produced success and notified Nextcloud. In a separate test, failure of the final rename left `config.json` missing because the old file had already been unlinked. The loader does not recover the temporary file.

**Fix and verify.** Check every write and finalization step. Keep the original as a backup until the new file is installed. Restore on error and recover interrupted swaps at boot. Inject failures at each step and verify that a valid configuration remains available and failed saves never signal sync success.

### A4. File manager actions can target a shorter sibling

[SD filename capacity](../sdkconfig.defaults#L84) · [Entry storage](../main/apps/app_files.c#L1324) · [Selected path](../main/apps/app_files.c#L193) · [Deletion](../main/apps/app_files.c#L431)

The SD configuration supports 255-character names. A directory entry stores only 127 bytes plus the terminator, even though metadata may come from the full name. The check selected a name consisting of 127 `a` characters followed by `.txt`. The action path resolved to the 127-character prefix. If that sibling exists, rename or delete can act on it. [Path joining](../main/apps/app_files.c#L133) also silently shortens long paths.

**Fix and verify.** Preserve exact names for operations and abbreviate only display labels. Have path construction return failure when the result cannot fit. Check two names sharing the first 127 bytes, multibyte names and a path over 511 bytes. The selected entry must resolve exactly or the action must be refused.

### A5. Switching task lists can leave the previous list editable under a new heading

[List switch](../main/core/caldav.c#L1939) · [Busy worker](../main/core/caldav.c#L1819) · [List header](../main/apps/app_todo.c#L191) · [Delete target](../main/core/caldav.c#L1729)

Selecting list B persists its name and href before a refresh succeeds. The selector ignores the worker's return value. With a busy worker, the check observed `ESP_OK`, B in settings and A's task in memory. A failed REPORT also retains the previous snapshot. On redraw, the header uses settings while actions resolve the old tasks' UIDs and hrefs. A delete can therefore affect A while the user is viewing B.

**Fix and verify.** Bind each snapshot to the account and list href. Publish the heading and rows together, reject stale completions and disable edits while the requested list has no matching snapshot. Verify a busy worker, an offline switch and a late response from A.

### A6. Toggling a task can overwrite another client's edit

[Toggle GET and PUT](../main/core/caldav.c#L1465) · [Request headers](../main/core/caldav.c#L254) · [Delete validation](../main/core/caldav.c#L1737)

When both the cached task and the GET response lack an ETag, the toggle still sends a complete calendar resource with no `If-Match`. The mock captured this unconditional PUT. An edit made by a second client between GET and PUT would be overwritten on a server accepting the request.

**Fix and verify.** Require a strong validator for the version being patched. Refresh or report a conflict when it is unavailable. Test missing and weak validators, a changed tag, HTTP 412 and a matching strong tag. Only the last case should complete the toggle successfully.

### A7. Camera captures can overwrite one another and falsely report success

[Stream](../main/apps/app_video.c#L1503) · [UVC](../main/apps/app_uvc.c#L411) · [KVM](../main/apps/app_kvm.c#L537)

Each capture path names files to the second and opens them with `wb`. In the stream check, two captures at the same time left only the second payload. A third capture with a zero-byte write left an empty file and still displayed the filename and notified sync. UVC and KVM contain the same unchecked write and close sequence by inspection.

**Fix and verify.** Share a capture helper that reserves a unique name, checks writes and close, removes partial outputs and notifies sync only on success. Test rapid captures and a full card on all three paths.

## Medium priority

### A8. Sheet edits can be saved as invalid UTF-8

[Cell size](../main/apps/app_markdown.c#L29) · [Commit](../main/apps/app_markdown.c#L407) · [Save](../main/apps/app_markdown.c#L287)

Both commit and save copy at most 63 bytes. The check entered 62 ASCII characters followed by `中`. Serialization succeeded with only the first byte of the final character. Longer ASCII input is silently shortened too.

**Fix and verify.** Validate the UTF-8 byte length before commit and save. Keep rejected text visible for correction or grow the storage. Test 63 and 64 bytes and a multibyte character crossing the limit.

### A9. A literal pipe changes the sheet's column structure

[Parser](../main/apps/app_markdown.c#L217) · [Serializer](../main/apps/app_markdown.c#L264)

The serializer inserts cell text verbatim and the parser splits at every pipe. One cell containing `east|west` saved successfully and reopened as two cells. Existing escaped pipes also need handling when deciding whether a document can open in sheet mode.

**Fix and verify.** Use a shared escaping rule for detection, parsing and serialization, or reject unsupported text before saving. Round-trip pipes, backslashes and empty adjacent cells without changing column counts or contents.

### A10. A concurrent remote update can be hidden by the post-upload folder ETag

[Post-write ETag](../main/core/nextcloud.c#L2343) · [Automatic comparison](../main/core/nextcloud.c#L2181) · [Early exit](../main/core/nextcloud.c#L2208)

The check simulated a second client changing `note.md` after the device's PUT and before the folder ETag refresh. The cache paired the device's old file ETag with the newer folder ETag. The next local scan found no changes and the automatic comparison skipped the remote walk. A push notification can hit the same comparison. The update can remain invisible until a manual walk or another folder change.

**Fix and verify.** Invalidate the folder ETag after remote writes or verify the new inventory before marking it current. Repeat the interleaving and require the next automatic pass to fetch the later version without another server change.

### A11. Calendar events near midnight can disappear from both months

[UTC query bounds](../main/core/caldav.c#L1182) · [Local conversion](../main/core/caldav.c#L447) · [Month filter](../main/core/caldav.c#L1231)

At UTC+8, `2026-11-30 16:30 UTC` is December 1 at 00:30. The November query returned the event, then local-month filtering rejected it. The December query starts at December 1 00:00 UTC, after this short event ended. The mock returned no event for December and both snapshots were empty.

**Fix and verify.** Convert local midnight at each month boundary to UTC independently for the query. Verify positive and negative offsets, a daylight-saving transition and December to January rollover. Each short event should appear in its local month.

## Low priority

### A12. Chained calculations show different decimal and hexadecimal answers

[Answer update](../main/apps/app_calc.c#L252) · [Operator chaining](../main/apps/app_calc.c#L270) · [Base previews](../main/apps/app_calc.c#L315)

Entering `5 = + 1 =` displayed decimal `6` and hexadecimal `0x7`. Evaluation stores 6 in `s_ans`, then the preview evaluates `Ans+1` again against the updated answer. The binary display uses the same second result.

**Fix and verify.** Pass one evaluated value to all three displays. Recheck chaining and history recall with expressions that reference `Ans`.

## Verification and limits

Run from the repository root with Python 3 and a GNU11-compatible `cc`. The audit script builds temporary C programs from the reviewed source. It reuses the sync and CalDAV test fixtures and runs those two baseline tests again. Its assertions describe the observed defects on this revision. A successful run reproduces the problems. After fixes, convert the corresponding checks to assert the desired behavior.

```sh
for test in tests/test_*.py; do python3 "$test" || exit 1; done
python3 audit/reproduce.py
```

With ESP-IDF 5.5.6 activated, `idf.py -DIDF_TARGET=esp32p4 build` succeeded using LVGL 9.6.1. The application occupied `0x6d95c0` bytes of the `0x800000`-byte partition, leaving 14% free. The build emitted warnings, including deprecated LVGL calls and format warnings in vendored libssh2.

This was a targeted correctness and data-integrity review of first-party firmware. The checks used temporary host files, simulated failures, mocked HTTP and selected UI functions. No physical Tab5, live server, camera, power interruption or on-device task scheduling was tested. Bundled ELF applications and third-party libraries were outside the detailed review.
