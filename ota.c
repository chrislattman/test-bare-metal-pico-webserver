/*
 * Over-the-air firmware update for the Pico 2 W (RP2350). See ota.h.
 *
 * - Slots are the bootrom's A/B partitions from the partition table (pt.json).
 * - An uploaded ELF file is streamed straight into the other partition. Only
 *   the PT_LOAD segments that land in flash are written, byte for byte (the
 *   same data as the .bin). The file name and extension don't matter.
 * - Images are built with PICO_CRT0_IMAGE_TYPE_TBYB=1. After a "flash update"
 *   reboot the new image runs once on trial; ota_confirm() calls
 *   rom_explicit_buy(). If the watchdog resets the chip first, the bootrom
 *   boots the previous image instead, because the new one was never bought.
 *
 * The board_* functions are the RP2350-specific part; the update flow that
 * uses them is at the end of the file.
 */
#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"
#include "pico/bootrom.h"
#include "pico/flash.h"
#include "hardware/flash.h"
#include "hardware/watchdog.h"
#include "hardware/structs/watchdog.h"
#include "boot/picobin.h"
#include "boot/picoboot_constants.h"
#include "FreeRTOS.h"
#include "task.h"

#include "ota.h"

#define OTA_LOG(...) do { printf(__VA_ARGS__); printf("\n"); } while (0)

/* How long a trial boot gets to call ota_confirm() before it is rolled back.
 * Room for about four of server.c's 30 s Wi-Fi join attempts. */
#define OTA_TRIAL_DEADLINE_MS   120000

/* Watchdog period while on trial; the guard task feeds it every second until
 * the deadline (RP2350 maximum is ~16.7 s) */
#define OTA_WATCHDOG_MS         8000

/* State of this boot, filled in by board_boot_init() */
typedef struct {
    const char *running;        /* slot this image runs from: "A", "B" or "none" */
    const char *target;         /* slot an upload goes to: "A", "B" or "none" */
    bool        trial;          /* this image hasn't been confirmed yet */
    const char *last_update;    /* "none", "applied" or "rolled back" */
    const char *setup_error;    /* why uploads can't work on this boot, or NULL */
} boot_state_t;

static void board_wdt_feed(void);

/* Watchdog scratch registers 0-3 are free for the application (the bootrom
 * and SDK use 4-7) and survive a watchdog reset, but not a power cycle. They
 * record which partition the last upload went to, so the next boot can tell
 * whether that update stuck or was rolled back. */
#define OTA_MARKER_MAGIC        0x07a0b007u
#define OTA_MARKER_REG          0
#define OTA_MARKER_PART_REG     1

/* The partition table this firmware expects (see pt.json) */
#define OTA_PARTITION_A         0

/* Minimal ELF32 definitions (newlib has no <elf.h>) */
#define ELF_PT_LOAD             1
#define ELF_ET_EXEC             2
#define ELF_EM_ARM              40
#define ELF_EM_RISCV            243

typedef struct {
    uint8_t  e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint32_t e_entry;
    uint32_t e_phoff;
    uint32_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} elf32_ehdr_t;

typedef struct {
    uint32_t p_type;
    uint32_t p_offset;
    uint32_t p_vaddr;
    uint32_t p_paddr;
    uint32_t p_filesz;
    uint32_t p_memsz;
    uint32_t p_flags;
    uint32_t p_align;
} elf32_phdr_t;

#define OTA_HDR_MAX             1024    /* ELF header + program headers must fit */
#define OTA_MAX_SEGS            16

/* ---- Boot state (written before the scheduler starts or by main_task) ---- */

static int running_partition = BOOT_PARTITION_NONE;
static int target_partition = BOOT_PARTITION_NONE;
static uint32_t target_offset, target_size;    /* flash storage offsets */
static uint8_t boot_type;

/* Work area for bootrom calls (needs 3264 bytes; explicit_buy needs 4 KiB).
 * Used by board_boot_init() and the confirm calls before uploads are
 * enabled, and afterwards only by board_upload_finish(). */
static uint8_t workarea[4096] __aligned(4);

/* ---- Upload state (tcpip thread only) ---- */

static uint8_t sector0_buf[FLASH_SECTOR_SIZE] __aligned(4);
static uint8_t sector_buf[FLASH_SECTOR_SIZE] __aligned(4);

static struct {
    uint32_t max_len;       /* upper bound on the ELF size (the request's Content-Length) */
    uint32_t received;      /* bytes of the ELF consumed so far */

    uint8_t  hdr[OTA_HDR_MAX];
    uint32_t hdr_len;
    uint32_t hdr_need;
    bool     hdr_done;

    struct {
        uint32_t off;       /* file offset of the segment's data */
        uint32_t end;       /* off + p_filesz */
        uint32_t rel;       /* p_paddr - XIP_BASE: offset within the partition */
    } segs[OTA_MAX_SEGS];
    int      nsegs;
    uint32_t data_end;      /* end of the last segment's data in the file */

    int32_t  cur_sector;    /* partition-relative sector held in sector_buf, or -1 */
    uint32_t next_sector;   /* first sector (>= 1) not yet erased or written */
} up;

/* ---- Flash helpers ---- */

typedef struct {
    uint32_t       offset;
    const uint8_t *data;    /* NULL: erase only */
} flash_job_t;

static void flash_job(void *param)
{
    const flash_job_t *job = param;

    flash_range_erase(job->offset, FLASH_SECTOR_SIZE);
    if (job->data) {
        flash_range_program(job->offset, job->data, FLASH_SECTOR_SIZE);
    }
}

/* Erases, and optionally programs and verifies, one 4 KiB sector at a flash
 * storage offset. flash_safe_execute() disables interrupts; core 1 is unused
 * (single-core FreeRTOS, PICO_FLASH_ASSUME_CORE1_SAFE=1). */
static bool flash_sector(uint32_t offset, const uint8_t *data)
{
    flash_job_t job = { .offset = offset, .data = data };

    if (flash_safe_execute(flash_job, &job, 1000) != PICO_OK) {
        return false;
    }
    if (data && memcmp((const void *) (XIP_NOCACHE_NOALLOC_NOTRANSLATE_BASE + offset),
            data, FLASH_SECTOR_SIZE) != 0) {
        return false;
    }
    return true;
}

static int partition_location(int partition, uint32_t *offset, uint32_t *size)
{
    uint32_t buf[3];
    int rc = rom_get_partition_table_info(buf, count_of(buf),
            PT_INFO_PARTITION_LOCATION_AND_FLAGS | PT_INFO_SINGLE_PARTITION | ((uint32_t) partition << 24));

    if (rc != 3 || buf[0] != (PT_INFO_PARTITION_LOCATION_AND_FLAGS | PT_INFO_SINGLE_PARTITION)) {
        return rc < 0 ? rc : PICO_ERROR_INVALID_DATA;
    }
    uint32_t first = (buf[1] >> PICOBIN_PARTITION_LOCATION_FIRST_SECTOR_LSB) & 0x1fffu;
    uint32_t last = (buf[1] >> PICOBIN_PARTITION_LOCATION_LAST_SECTOR_LSB) & 0x1fffu;
    *offset = first * FLASH_SECTOR_SIZE;
    *size = (last + 1 - first) * FLASH_SECTOR_SIZE;
    return PICO_OK;
}

static const char *partition_name(int partition)
{
    if (partition == OTA_PARTITION_A) {
        return "A";
    }
    if (partition >= 0 && partition == rom_get_b_partition(OTA_PARTITION_A)) {
        return "B";
    }
    return "none";
}

/* ---- Boot / rollback ---- */

static void board_boot_init(boot_state_t *boot)
{
    boot_info_t info;
    bool trial = false;
    int b, rc;

    if (rom_get_boot_info(&info)) {
        running_partition = info.partition;
        boot_type = info.boot_type & ~BOOT_TYPE_CHAINED_FLAG;
        trial = (info.tbyb_and_update_info & BOOT_TBYB_AND_UPDATE_FLAG_BUY_PENDING) != 0;
    }
    boot->trial = trial;

    if (watchdog_hw->scratch[OTA_MARKER_REG] == OTA_MARKER_MAGIC) {
        if ((int) watchdog_hw->scratch[OTA_MARKER_PART_REG] != running_partition) {
            boot->last_update = "rolled back";
            watchdog_hw->scratch[OTA_MARKER_REG] = 0;
        } else if (!trial) {
            boot->last_update = "applied";
            watchdog_hw->scratch[OTA_MARKER_REG] = 0;
        }
        /* else: on trial; board_confirmed() records the result */
    }

    /* After a watchdog or RAM boot the bootrom may not have the partition
     * table loaded; this is a no-op if it already does. */
    if (rom_load_partition_table(workarea, sizeof(workarea), false) != BOOTROM_OK
            || running_partition < 0) {
        boot->setup_error = "no partition table: flash pt.json first (see README)";
        return;
    }
    boot->running = partition_name(running_partition);
    if ((b = rom_get_b_partition(OTA_PARTITION_A)) < 0) {
        boot->setup_error = "the partition table has no A/B pair (see pt.json)";
        return;
    }
    if (running_partition == OTA_PARTITION_A) {
        target_partition = b;
    } else if (running_partition == b) {
        target_partition = OTA_PARTITION_A;
    } else {
        boot->setup_error = "not running from partition A or B";
        return;
    }
    if ((rc = partition_location(target_partition, &target_offset, &target_size)) != PICO_OK) {
        OTA_LOG("OTA: get_partition_table_info failed: %d", rc);
        boot->setup_error = "could not read the partition table";
        target_partition = BOOT_PARTITION_NONE;
        return;
    }
    boot->target = partition_name(target_partition);
    boot->setup_error = NULL;
}

static void board_wdt_start(uint32_t timeout_ms)
{
    watchdog_enable(timeout_ms, true);
}

static void board_wdt_feed(void)
{
    watchdog_update();
}

static void board_wdt_stop(void)
{
    watchdog_disable();
}

static bool board_buy(const char **err)
{
    int rc = rom_explicit_buy(workarea, sizeof(workarea));

    if (rc != BOOTROM_OK) {
        OTA_LOG("OTA: explicit_buy failed: %d", rc);
        *err = "rom_explicit_buy failed";
        return false;
    }
    return true;
}

static const char *board_confirmed(void)
{
    int rc;

    /* After a flash update boot, make sure a normal boot picks this image too.
     * With equal (or no) versions the bootrom could otherwise prefer the image
     * in the other partition; explicit_buy only invalidates it for a version
     * downgrade. Bumping pico_set_binary_version() each release avoids this. */
    if (boot_type == BOOT_TYPE_FLASH_UPDATE && target_partition >= 0) {
        rc = rom_pick_ab_partition(workarea, sizeof(workarea), OTA_PARTITION_A, 0);
        if (rc >= 0 && rc != running_partition) {
            OTA_LOG("OTA: a normal boot would pick partition %s; invalidating it", partition_name(rc));
            if (!flash_sector(target_offset, NULL)) {
                OTA_LOG("OTA: erasing the first sector of partition %s failed", partition_name(rc));
            }
        }
    }

    if (watchdog_hw->scratch[OTA_MARKER_REG] == OTA_MARKER_MAGIC) {
        watchdog_hw->scratch[OTA_MARKER_REG] = 0;
        return "applied";
    }
    return NULL;
}

/* ---- Upload ---- */

static void board_upload_abort(void)
{
    /* Sector 0 of the target was erased in board_upload_begin() and is only
     * written once the whole image has been validated, so the partition is
     * not bootable. */
}

static bool board_upload_begin(uint32_t max_len, const char **err)
{
    if (max_len < sizeof(elf32_ehdr_t)) {
        *err = "the file is too small to be an ELF file";
        return false;
    }

    /* Invalidate the old image in the target partition before writing
     * anything, so an interrupted upload can never leave a bootable mix */
    if (!flash_sector(target_offset, NULL)) {
        *err = "erasing the target partition failed";
        return false;
    }

    memset(&up, 0, sizeof(up));
    up.max_len = max_len;
    up.hdr_need = sizeof(elf32_ehdr_t);
    up.cur_sector = -1;
    up.next_sector = 1;
    memset(sector0_buf, 0xff, sizeof(sector0_buf));
    return true;
}

static bool flush_sector(const char **err)
{
    if (up.cur_sector < 0) {
        return true;
    }
    /* Erase any whole sectors skipped between segments */
    for (; up.next_sector < (uint32_t) up.cur_sector; up.next_sector++) {
        if (!flash_sector(target_offset + up.next_sector * FLASH_SECTOR_SIZE, NULL)) {
            *err = "flash erase failed";
            return false;
        }
    }
    if (!flash_sector(target_offset + (uint32_t) up.cur_sector * FLASH_SECTOR_SIZE, sector_buf)) {
        *err = "flash write or verify failed";
        return false;
    }
    up.next_sector = (uint32_t) up.cur_sector + 1;
    up.cur_sector = -1;
    return true;
}

/* Copies image bytes destined for partition offset rel. Sector 0 is held back
 * in sector0_buf; other sectors must arrive in increasing order. */
static bool image_write(uint32_t rel, const uint8_t *src, uint32_t n, const char **err)
{
    while (n) {
        uint32_t sector = rel / FLASH_SECTOR_SIZE;
        uint32_t in_sector = rel % FLASH_SECTOR_SIZE;
        uint32_t chunk = MIN(n, FLASH_SECTOR_SIZE - in_sector);
        uint8_t *dst;

        if (sector == 0) {
            dst = sector0_buf;
        } else {
            if ((int32_t) sector != up.cur_sector) {
                if (sector < up.next_sector || (int32_t) sector < up.cur_sector) {
                    *err = "the ELF's flash segments are not in address order";
                    return false;
                }
                if (!flush_sector(err)) {
                    return false;
                }
                up.cur_sector = (int32_t) sector;
                memset(sector_buf, 0xff, sizeof(sector_buf));
            }
            dst = sector_buf;
        }
        memcpy(dst + in_sector, src, chunk);
        rel += chunk;
        src += chunk;
        n -= chunk;
    }
    return true;
}

/* Routes a run of ELF file bytes at file offset off to the segments it overlaps */
static bool segments_write(uint32_t off, const uint8_t *data, uint32_t len, const char **err)
{
    for (int i = 0; i < up.nsegs; i++) {
        uint32_t lo = MAX(off, up.segs[i].off);
        uint32_t hi = MIN(off + len, up.segs[i].end);

        if (lo < hi && !image_write(up.segs[i].rel + (lo - up.segs[i].off), data + (lo - off), hi - lo, err)) {
            return false;
        }
    }
    return true;
}

static bool parse_ehdr(const char **err)
{
    elf32_ehdr_t eh;

    memcpy(&eh, up.hdr, sizeof(eh));
    if (memcmp(eh.e_ident, "\x7f" "ELF", 4) != 0) {
        *err = "not an ELF file";
        return false;
    }
    if (eh.e_ident[4] != 1 || eh.e_ident[5] != 1) {
        *err = "not a 32-bit little-endian ELF file";
        return false;
    }
    if (eh.e_type != ELF_ET_EXEC || (eh.e_machine != ELF_EM_ARM && eh.e_machine != ELF_EM_RISCV)) {
        *err = "not an Arm or RISC-V executable";
        return false;
    }
    if (eh.e_phentsize != sizeof(elf32_phdr_t) || eh.e_phnum == 0 || eh.e_phoff < sizeof(eh)
            || eh.e_phoff + (uint32_t) eh.e_phnum * sizeof(elf32_phdr_t) > OTA_HDR_MAX) {
        *err = "unsupported ELF program header layout";
        return false;
    }
    up.hdr_need = eh.e_phoff + (uint32_t) eh.e_phnum * sizeof(elf32_phdr_t);
    return true;
}

static bool parse_phdrs(const char **err)
{
    elf32_ehdr_t eh;
    elf32_phdr_t ph;

    memcpy(&eh, up.hdr, sizeof(eh));
    for (int i = 0; i < eh.e_phnum; i++) {
        memcpy(&ph, up.hdr + eh.e_phoff + (uint32_t) i * sizeof(ph), sizeof(ph));
        if (ph.p_type != ELF_PT_LOAD || ph.p_filesz == 0) {
            continue;
        }
        if (ph.p_paddr < XIP_BASE || ph.p_paddr >= XIP_BASE + 0x01000000u) {
            *err = "the image loads data outside flash (RAM-only images aren't supported)";
            return false;
        }
        if (ph.p_paddr - XIP_BASE + ph.p_filesz > target_size) {
            *err = "the image is larger than the partition";
            return false;
        }
        if (ph.p_offset + ph.p_filesz < ph.p_offset || ph.p_offset + ph.p_filesz > up.max_len) {
            *err = "the ELF file is truncated";
            return false;
        }
        if (up.nsegs == OTA_MAX_SEGS) {
            *err = "too many ELF segments";
            return false;
        }
        /* Insert, keeping segs sorted by file offset */
        int j = up.nsegs++;
        for (; j > 0 && up.segs[j - 1].off > ph.p_offset; j--) {
            up.segs[j] = up.segs[j - 1];
        }
        up.segs[j].off = ph.p_offset;
        up.segs[j].end = ph.p_offset + ph.p_filesz;
        up.segs[j].rel = ph.p_paddr - XIP_BASE;
    }
    if (up.nsegs == 0) {
        *err = "the ELF file has no flash contents";
        return false;
    }
    for (int i = 1; i < up.nsegs; i++) {
        if (up.segs[i].off < up.segs[i - 1].end) {
            *err = "overlapping ELF segments";
            return false;
        }
    }
    up.data_end = up.segs[up.nsegs - 1].end;
    return true;
}

static bool board_upload_write(const uint8_t *data, size_t len, const char **err)
{
    if (len > up.max_len - up.received) {
        *err = "more data than Content-Length";
        return false;
    }

    /* Collect the ELF header and program headers first */
    while (!up.hdr_done && len) {
        uint32_t take = MIN(len, up.hdr_need - up.hdr_len);

        memcpy(up.hdr + up.hdr_len, data, take);
        up.hdr_len += take;
        up.received += take;
        data += take;
        len -= take;
        if (up.hdr_len < up.hdr_need) {
            break;
        }
        if (up.hdr_need == sizeof(elf32_ehdr_t)) {
            if (!parse_ehdr(err)) {
                return false;
            }
            if (up.hdr_len < up.hdr_need) {
                continue;
            }
        }
        if (!parse_phdrs(err)) {
            return false;
        }
        up.hdr_done = true;
        /* The buffered header bytes may belong to a segment too */
        if (!segments_write(0, up.hdr, up.hdr_len, err)) {
            return false;
        }
    }

    if (up.hdr_done && len) {
        if (!segments_write(up.received, data, (uint32_t) len, err)) {
            return false;
        }
        up.received += (uint32_t) len;
    }
    return true;
}

static bool board_upload_finish(const char **err)
{
    bool found_block = false;
    int rc;

    /* The caller knows whether the whole file arrived; here, check that
     * everything destined for flash did */
    if (!up.hdr_done || up.received < up.data_end) {
        *err = "the upload was incomplete";
        return false;
    }
    if (!flush_sector(err)) {
        return false;
    }

    /* The bootrom requires the image's first block (IMAGE_DEF) to start in
     * the first 4 KiB of the partition */
    for (uint32_t i = 0; i < FLASH_SECTOR_SIZE; i += 4) {
        uint32_t word;
        memcpy(&word, sector0_buf + i, sizeof(word));
        if (word == PICOBIN_BLOCK_MARKER_START) {
            found_block = true;
            break;
        }
    }
    if (!found_block) {
        *err = "no RP2350 image block in the first 4 KB (not an RP2350 binary?)";
        return false;
    }
    if (!flash_sector(target_offset, sector0_buf)) {
        *err = "flash write or verify failed";
        return false;
    }

    /* Ask the bootrom which partition it would boot if we did a flash update
     * boot of the new one now. It checks the image (block structure, chip and
     * CPU type); if it would fall back to the running image, the new one is
     * invalid. */
    rc = rom_pick_ab_partition(workarea, sizeof(workarea), OTA_PARTITION_A, XIP_BASE + target_offset);
    if (rc != target_partition) {
        OTA_LOG("OTA: pick_ab_partition returned %d", rc);
        flash_sector(target_offset, NULL);
        *err = rc < 0 ? "the bootrom could not check the new image"
                      : "the bootrom rejected the image (not a valid RP2350 executable?)";
        return false;
    }

    watchdog_hw->scratch[OTA_MARKER_PART_REG] = (uint32_t) target_partition;
    watchdog_hw->scratch[OTA_MARKER_REG] = OTA_MARKER_MAGIC;
    return true;
}

static void board_reboot_into_update(uint32_t delay_ms)
{
    /* Same reboot picotool -x and BOOTSEL drag-and-drop use: the partition
     * starting at this address is preferred for this one boot, which is
     * what allows a TBYB image to run on trial */
    rom_reboot(REBOOT2_FLAG_REBOOT_TYPE_FLASH_UPDATE, delay_ms, XIP_BASE + target_offset, 0);
}

/* ---- Update flow (trial, confirm, rollback guard, uploads) ---- */

/* Written by ota_boot_init() before the scheduler starts */
static boot_state_t boot = {
    .running = "none",
    .target = "none",
    .last_update = "none",
    .setup_error = "not initialised",
};
static volatile bool confirmed;
static bool buy_failed;

/* tcpip thread only */
static bool upload_active;

/*
 * Feeds the watchdog until the image is confirmed or the trial deadline
 * passes. After the deadline the watchdog resets the board, and the previous
 * image boots again.
 */
static void boot_guard_task(void *params)
{
    TickType_t start = xTaskGetTickCount();
    bool announced = false;

    (void) params;
    while (!confirmed) {
        if (xTaskGetTickCount() - start < pdMS_TO_TICKS(OTA_TRIAL_DEADLINE_MS)) {
            board_wdt_feed();
        } else if (!announced) {
            OTA_LOG("OTA: image not confirmed within %d ms, letting the watchdog roll it back",
                    (int) OTA_TRIAL_DEADLINE_MS);
            announced = true;
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    vTaskDelete(NULL);
}

void ota_boot_init(void)
{
    board_boot_init(&boot);

    if (boot.trial) {
        /* Arm the watchdog before anything else can hang. The guard task
         * keeps it fed only until the trial deadline. */
        board_wdt_start(OTA_WATCHDOG_MS);
        if (xTaskCreate(boot_guard_task, "BootGuard", 512, NULL, tskIDLE_PRIORITY + 1, NULL) != pdPASS) {
            OTA_LOG("OTA: could not start the boot guard; the watchdog will roll back");
        }
    }
    OTA_LOG("OTA: running from slot %s (%s)%s%s", boot.running, boot.trial ? "trial" : "confirmed",
            boot.setup_error ? ", updates unavailable: " : "", boot.setup_error ? boot.setup_error : "");
}

void ota_confirm(void)
{
    const char *err, *result;

    if (confirmed) {
        return;
    }
    if (boot.trial) {
        if (!board_buy(&err)) {
            /* Not confirmed: leave the guard running so the watchdog rolls back */
            OTA_LOG("OTA: confirming the image failed: %s", err);
            buy_failed = true;
            return;
        }
        board_wdt_stop();
        OTA_LOG("OTA: image in slot %s confirmed", boot.running);
    }
    if ((result = board_confirmed()) != NULL) {
        boot.last_update = result;
    }
    confirmed = true;
}

const char *ota_running_slot_name(void) { return boot.running; }
const char *ota_target_slot_name(void)  { return boot.target; }
const char *ota_state(void)             { return confirmed ? "confirmed" : "trial"; }
const char *ota_last_update(void)       { return boot.last_update; }

const char *ota_update_unavailable_reason(void)
{
    if (boot.setup_error) {
        return boot.setup_error;
    }
    if (buy_failed) {
        return "confirming this image failed; it will be rolled back";
    }
    if (!confirmed) {
        return "waiting for this image to be confirmed";
    }
    return NULL;
}

bool ota_upload_active(void)
{
    return upload_active;
}

bool ota_upload_begin(uint32_t max_len, const char **err)
{
    const char *reason = ota_update_unavailable_reason();

    if (upload_active) {
        *err = "another upload is in progress";
        return false;
    }
    if (reason) {
        *err = reason;
        return false;
    }
    if (!board_upload_begin(max_len, err)) {
        return false;
    }
    upload_active = true;
    OTA_LOG("OTA: receiving up to %lu bytes for slot %s", (unsigned long) max_len, boot.target);
    return true;
}

bool ota_upload_write(const uint8_t *data, size_t len, const char **err)
{
    if (!upload_active) {
        *err = "no upload in progress";
        return false;
    }
    return board_upload_write(data, len, err);
}

bool ota_upload_finish(const char **err)
{
    if (!upload_active) {
        *err = "no upload in progress";
        return false;
    }
    upload_active = false;
    if (!board_upload_finish(err)) {
        return false;
    }
    OTA_LOG("OTA: slot %s written and checked; it boots on trial next", boot.target);
    return true;
}

void ota_upload_abort(void)
{
    if (upload_active) {
        upload_active = false;
        board_upload_abort();
    }
}

void ota_reboot_into_update(uint32_t delay_ms)
{
    board_reboot_into_update(delay_ms);
}
