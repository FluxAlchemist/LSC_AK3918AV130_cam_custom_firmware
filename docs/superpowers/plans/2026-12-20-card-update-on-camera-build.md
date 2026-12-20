# Card update built on the camera — Implementation Plan (design step 1)

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** An installed camera that boots with a card holding a newer payload builds its own APP
image from its running `/usr` plus the card's payload, checks it, flashes it and restarts:
no per-unit PC build.

**Architecture:** The setup flow's step script (`tools/setup_mode/card/setup.sh`, steps `unit`
`build` `verify` `flash` `reboot`) *is* the shared builder; it already sources unit files from
a mounted `/usr` and takes every path from `AKS_*` variables. A new driver,
`sbin/card_update.sh` in the image, is started by `main.sh` at boot (step 3b, after
`sd_update.sh`), decides whether the card's payload differs from the running one, copies the
card's tools to `/tmp`, runs those steps and reports to the card. The image records its
payload identity (`/usr/VERSION`, `/usr/payload.md5`). Pre-flash gates in `setup.sh verify`
refuse any image that would lose this card path.

**Tech Stack:** POSIX sh (busybox ash on the camera, from ROOTFS only once `/usr` is being
flashed), bash test harnesses under WSL with qemu-arm for the ARM tools.

**Spec:** `docs/superpowers/specs/2026-12-20-install-update-ux-design.md` (§2, §3, "Keeping
the card path alive", "Migration of installed cameras").

## Global Constraints

- `/etc/config` is never written by an update.
- Everything that runs during and after the flash lives in `/tmp` and uses only ROOTFS
  `/bin` `/sbin` tools plus busybox applet links made in `/tmp` (as `setup.sh` does now).
- Restart only via `setup.sh reboot` (reboot -f, then stop the watchdog feeder).
- Image: gzip, 128 KiB blocks, `-all-root`, padded with 0xFF to exactly 5,242,880 bytes.
- Shell scripts stay LF, start with `#!/bin/sh`, pass `sh -n` and `busybox sh -n`.
- No vendor firmware (dumps) on a card, in a release or in git.
- Never flash or restart a real camera without the user's go (task 5).

## Review Focus

1. **Card left in after a successful update** — next boot must do nothing (no rebuild loop).
   Test: task 3, case "second boot".
2. **An update that fails before flashing** — boot must continue normally, and the next boots
   must not rebuild the same failing payload every time (1–2 min each). Test: task 3, case
   "failed marker".
3. **A damaged card** (tool or payload file not matching its MD5SUMS) — refused before
   anything is staged or flashed. Test: task 3, case "damaged card".
4. **A release whose `main.sh` lost the card hook** — refused at `verify`, APP untouched.
   Test: task 2.
5. **Flash fails three times** — APP is partly written: no restart, no return to `main.sh`,
   error blink, reason in the card log. Test: task 3, case "flash fails".

(Out of reach of tests, accepted in the spec: power loss during the flash.)

---

### Task 0: Commit the pending work first

Today's uncommitted changes (`main.sh` boot status §5b, `tools/clean_app/README.md`,
`tools/setup_mode/card/hostapd` debug shell, `docs/sd_card_ap_setup.md` line) go in as their
own commit(s) before task 1, with the user's OK, so this plan's diffs stay clean.

### Task 1: Payload identity in the image

**Files:**
- Create: `VERSION` (repo root, one line: `2026.12.1`)
- Modify: `tools/clean_app/assemble_app.sh`, `tools/setup_mode/make_card.sh`,
  `tools/clean_app/build_clean_app.sh`, `tools/setup_mode/card/setup.sh` (unit step skip list),
  `tools/setup_mode/test_setupd_local.sh` (case 1 comparison)
- Test: `tools/setup_mode/test_setupd_local.sh`, a `build_clean_app.sh` run

**Interfaces:**
- Produces: payload files `VERSION` and `MD5SUMS` at the payload root; in the image
  `/usr/VERSION` (copy of payload `VERSION`) and `/usr/payload.md5` (copy of payload
  `MD5SUMS`). Payload `VERSION` content: `<repo VERSION>+g<git short hash>` plus `-dirty`
  when the tree has changes. Payload `MD5SUMS` lists every payload file including
  `VERSION` and `sbin/card_update.sh`. Task 1 adds `card_update.sh` as a placeholder that
  only `exit 0`s, plus its call in `main.sh` step 3b, so the file list and the hook are
  final from the start; task 3 fills the script in.

- [ ] **Step 1: Write the failing checks.** In `test_setupd_local.sh` case 1, add:
  `check "image has /usr/VERSION = payload VERSION" "cmp -s $T/chk/new/VERSION $T/sd/ak_setup/payload/VERSION"`,
  `check "image has /usr/payload.md5 = payload MD5SUMS" "cmp -s $T/chk/new/payload.md5 $T/sd/ak_setup/payload/MD5SUMS"`,
  `check "image has sbin/card_update.sh" "cmp -s $T/chk/new/sbin/card_update.sh $T/sd/ak_setup/payload/sbin/card_update.sh"`;
  and add `-x VERSION -x payload.md5 -x card_update.sh` (and the matching `find` exclusions)
  to the existing "on-'camera' build = edd036d2 …" comparison.
- [ ] **Step 2: Run, expect the three new checks to FAIL.**
  `wsl -u root bash tools/setup_mode/test_setupd_local.sh <card from make_card.sh>`
- [ ] **Step 3: Implement.**
  - `assemble_app.sh`: add `sbin/card_update.sh` to the required "ours" list; copy payload
    `VERSION` → `$N/VERSION` and payload `MD5SUMS` → `$N/payload.md5` (both required, mode 0644).
  - `make_card.sh` and `build_clean_app.sh`: write payload `VERSION` as above, include
    `sbin/card_update.sh` (CR-stripped like main.sh) and `VERSION` in the payload and in its
    MD5SUMS; build_clean_app passes its payload's MD5SUMS through to assemble.
  - `build_clean_app.sh`: skip `./VERSION ./payload.md5 ./sbin/card_update.sh` in the
    "byte-identical to the dump" loop; add `sbin/card_update.sh` to its `sh -n` checks.
  - `setup.sh unit`: add `./VERSION|./payload.md5|./sbin/card_update.sh` to the
    staged-vs-`/usr` skip list.
  - `tools/clean_app/card_update.sh`: placeholder `#!/bin/sh` + `exit 0`.
  - `main.sh` step 3b: the hook line exactly as given in task 3 (after the `sd_update.sh`
    block, before `umount /mnt`).
- [ ] **Step 4: Run the harness and a `build_clean_app.sh` build** (unit 1 dump, as in
  `tools/clean_app/README.md`). Expected: harness `=== N passed, 0 failed`; builder prints
  `checks ok`, `round trip: identical`, `all stock-derived files byte-identical to the dump`.
- [ ] **Step 5: Commit** `VERSION`, the five modified scripts, the placeholder.

### Task 2: Pre-flash gates on the new image

**Files:**
- Modify: `tools/setup_mode/card/setup.sh` (`verify` step)
- Test: `tools/setup_mode/test_setupd_local.sh` (new case 6)

**Interfaces:**
- Produces: `setup.sh verify` fails with `@error` text starting `image would lose the card
  update:` when any gate fails; APP untouched.

Gates, run on the mounted new image (`$D/new`) inside `verify`, before the image counts as
verified: `sh -n` passes for `sbin/main.sh`, `sbin/sd_update.sh`, `sbin/card_update.sh`;
`bin/flash_tool` is present; in `sbin/main.sh` (comments excluded) the first line mentioning
`card_update.sh` comes before the first line mentioning `sensor_driver.sh`.

- [ ] **Step 1: Write the failing test.** Case 6 in the harness: a copy of the card whose
  `payload/sbin/main.sh` has every `card_update.sh` line deleted (MD5SUMS regenerated), full
  install with `allow_untested`; checks:
  `check "verify refuses: would lose the card update" "api log 40 | grep -q 'image would lose the card update'"`,
  `check "APP untouched" "cmp -s $T/mtd/mtd7 $DUMP/mtdblock7.bin"`,
  `check "flash step never ran" "grep -q 'flash=pending' $T/w"`.
- [ ] **Step 2: Run, expect FAIL** (today verify passes and the flash runs).
- [ ] **Step 3: Implement `boot_gates()` in setup.sh**, called in `verify` right after
  `image_checks`; on failure `umount $D/new` and `die "image would lose the card update: <reason>"`.
- [ ] **Step 4: Run the harness.** Expected: all cases pass, including case 1 (task 1's
  main.sh already has the hook, so the real payload passes the gates).
- [ ] **Step 5: Commit.**

### Task 3: `card_update.sh` and the boot hook

**Files:**
- Modify: `tools/clean_app/card_update.sh` (replace the placeholder; the main.sh hook is
  already in from task 1)
- Create: `tools/clean_app/test_card_update_local.sh`

**Interfaces:**
- Consumes: `setup.sh` steps `unit build verify flash reboot` and its `@msg/@error/@dirty`
  output protocol (header of setup.sh); task 1's `/usr/payload.md5`; task 2's gates.
- Produces: `card_update.sh` — run as `sh /tmp/card_update.sh` from main.sh. Exit 0 = boot
  continues (nothing to do, or refused before flashing). Never returns once the flash has
  started: restarts on success, hangs with the error blink if APP is partly written.
  Environment (defaults = camera): `CU_MNT=/mnt` `CU_USR=/usr` `CU_TMP=/tmp/ak_setup`
  `CU_MTD=/dev/mtd` `CU_WDT_PID=/tmp/wdt_feeder.pid` `CU_BUSYBOX=/bin/busybox`
  `CU_REBOOT=reboot`, and for tests only `CU_FLASH_TOOL` (fake) and `CU_WRAP` (a command
  prefix, e.g. `qemu-arm-static -cpu arm926`, used to run the card's ARM `mksquashfs` and
  `setupd` through wrapper scripts it writes in `CU_TMP` after the MD5 check).
  Card files: reads `ak_setup/{setup.sh,assemble_app.sh,mksquashfs,setupd,MD5SUMS}` and
  `ak_setup/payload/`; writes `ak_setup/update.log` (`[uptime] text` lines) and
  `ak_setup/update.failed` (one line: md5 of the card's `payload/MD5SUMS`).

Behaviour, in order:
1. No `$CU_MNT/ak_setup/payload/MD5SUMS` → exit 0 silently.
2. Card `payload/MD5SUMS` equals `$CU_USR/payload.md5` → exit 0 silently.
3. `ak_setup/update.failed` holds the md5 of the card's `payload/MD5SUMS` → log
   `skipped: this update failed before (delete ak_setup/update.failed to try again)`, exit 0.
4. Copy the five tools to `$CU_TMP`, check them against `ak_setup/MD5SUMS` (same loop as the
   card's `/hostapd`); mismatch → log `refused: damaged files on the card: …`, write
   `update.failed`, exit 0.
5. Log `updating <card VERSION> over <$CU_USR/VERSION or "unknown">`; LED blink 100/100
   (`/sys/class/leds/state_led`, skip if absent).
6. Run `setup.sh` steps `unit build verify flash` in order with `AKS_DIR=$CU_TMP
   AKS_SD=$CU_MNT AKS_USR=$CU_USR AKS_MTD=$CU_MTD AKS_WDT_PID=$CU_WDT_PID
   AKS_BUSYBOX=$CU_BUSYBOX AKS_REBOOT=$CU_REBOOT` (+ `AKS_FLASH_TOOL` when `CU_FLASH_TOOL`
   is set). Log every `@msg`/`@error` line without its prefix; drop mksquashfs/flash_tool
   progress lines (bare numbers, `\r` bars).
7. A step before `flash` fails → log `update failed at <step>: <error>`, write
   `update.failed`, LED back to blink 500/500, exit 0.
8. `flash` fails after `@dirty 1` → log `FLASH FAILED: APP is partly written. Recover with
   ak_update/app.squashfs = original_firmware/mtdblock7.bin, or UART.`, LED blink 1000/150,
   `while :; do sleep 3600; done`. (`flash` failing before `@dirty 1` → as 7.)
9. Success → log `flashed <md5>, restarting`, run `setup.sh reboot`.

main.sh step 3b, after the `sd_update.sh` block and before `umount /mnt`:
`if [ -d /mnt/ak_setup/payload ]; then cp /usr/sbin/card_update.sh /tmp/ && sh /tmp/card_update.sh; fi`
(the card is already mounted there when present).

- [ ] **Step 1: Write the failing harness** `test_card_update_local.sh CARD_DIR` (root, like
  `test_setupd_local.sh`; reuse its qemu lookup and fake flash_tool/reboot). World: `/usr` =
  unpacked `private/clean_app_build_20261220_unit1/ak_rtsp_clean_20261220_022438.squashfs`
  (an installed camera without `payload.md5`), `mtd7` = that image, card = copy of CARD_DIR,
  fake feeder pid. Cases and assertions:
  - *update:* exit status (after the fake reboot freezes it) shows `rebooted`; `mtd7` ==
    `card/ak_setup/build/app.squashfs`; unsquashed mtd7 has `VERSION` == card payload
    VERSION and `payload.md5` == card payload MD5SUMS; every non-payload file in it equals
    the old `/usr`; `update.log` contains `updating` and `flashed`.
  - *second boot:* `/usr` = the new image unpacked; run → exit 0 at once, `mtd7` unchanged,
    no new `update.log` lines.
  - *damaged card:* flip a byte in `card/ak_setup/mksquashfs`; exit 0, `mtd7` unchanged,
    log has `damaged files`, `update.failed` written.
  - *failed marker:* run again unchanged → exit 0, log has `skipped: this update failed
    before`; delete `update.failed`, restore the file → update runs.
  - *flash fails:* fake flash_tool fails; after 60 s the script is still running, log has
    `FLASH FAILED`, no `rebooted`; kill it.
  - *refused before flash:* payload `sbin/main.sh` without the hook (task 2) → exit 0,
    `mtd7` unchanged, log has `update failed at verify`.
- [ ] **Step 2: Run, expect FAIL** (placeholder exits 0, nothing flashed).
- [ ] **Step 3: Implement `card_update.sh`** as specified.
- [ ] **Step 4: Run** `wsl -u root bash tools/clean_app/test_card_update_local.sh <card>`,
  then `test_setupd_local.sh` and a `build_clean_app.sh` build. Expected: all pass;
  builder `checks ok` (its "every /usr path main.sh uses is in the image" check now covers
  `/usr/sbin/card_update.sh`).
- [ ] **Step 5: Commit.**

### Task 4: Docs

**Files:** `tools/clean_app/README.md` (card update + `VERSION`/`payload.md5`, update.log,
update.failed; build_clean_app as maintainer tool), `docs/sd_card_ap_setup.md` (§3.1 card
layout: `ak_setup/update.log`, `update.failed`; the gates in the verify step),
`README.md` (user path: "put the new release's `ak_setup/` on the card, power-cycle").

- [ ] **Step 1: Write the three sections.**
- [ ] **Step 2: Commit.**

### Task 5: Migrate the three cameras, hardware test (needs the user's go to flash)

**Files:** none in git; outputs in `private/` and `private/current_state.md`.

- [ ] **Step 1:** Build one migration image per unit with `build_clean_app.sh` from its own
  dump (unit 1: `private/vendor_dump/`, unit 2: `vendor_dump_unit2/` with its own unpacked
  ROOTFS, unit 3: `vendor_dump_unit3/` likewise), `FLASH_TOOL=private/tools/flash_tool_086bd8c1`.
  Expected per unit vs its current flash: only payload files and the three new ones differ.
- [ ] **Step 2 (user's go):** deliver each via `ak_update/app.squashfs` + `.md5`; after the
  restart check `update.log`, streams (`/`, `/sub`) and `cat /usr/VERSION` over telnet.
- [ ] **Step 3 (user's go):** card-update test on unit 3 (card F:): `make_card.sh` card with
  `VERSION` bumped to `2026.12.1-test`, copy only `ak_setup/` to the card, power-cycle,
  wait 3 min. Expected: `ak_setup/update.log` shows `updating … flashed … restarting`, the
  camera returns on the network, `/usr/VERSION` = the test version; a further power cycle
  with the card left in adds no new update lines.
- [ ] **Step 4:** Record results in `private/current_state.md`.
