# Raspberry Pi Pico 2 W web server with FreeRTOS + lwIP

This serves a firmware update page using lwIP's built-in HTTP server (`pico-sdk/lib/lwip/src/apps/http/httpd.c`).
Uploading the firmware's ELF file (any file name or extension) writes it to the inactive flash partition and
reboots into it. If the new firmware
doesn't come up, the RP2350 bootrom rolls back to the previous firmware.

Instructions:

- Run `git submodule update --init --recursive && git config submodule.pico-sdk.ignore all`
- Run `sed -i "s/-DPICOTOOL_NO_LIBUSB=1/-DPICOTOOL_NO_LIBUSB=0/g" pico-sdk/tools/Findpicotool.cmake`
- Run `sudo apt install gcc-arm-none-eabi libnewlib-arm-none-eabi libstdc++-arm-none-eabi-newlib`
- You need to set the `WIFI_SSID` and `WIFI_PASSWORD` environment variables for this example to work

To generate Makefiles:

```
PICO_SDK_PATH=$(git rev-parse --show-toplevel)/pico-sdk \
FREERTOS_KERNEL_PATH=$(git rev-parse --show-toplevel)/FreeRTOS-Kernel \
cmake -DPICO_BOARD=pico2_w -DPICOTOOL_FORCE_FETCH_FROM_GIT=ON -S . -B build
```

To build application and run on board: 

- Unplug USB cable from board
- Hold down BOOTSEL button while plugging in USB cable
- Run `cmake --build build --target run`

The web page is at `http://<board IP>:8080/` (the IP is printed on the serial console).

## Firmware updates

### How it works

- `pt.json` splits flash into two 2036K partitions, A (0) and B (1), linked as an A/B pair. The board runs
  from one of them; an upload goes to the other.
- The page is a plain HTML form that posts the ELF file to `/upload` as `multipart/form-data` (no JavaScript).
  The file name and extension don't matter, so ELF files without an `.elf` extension (e.g. Rust builds) work.
  `server.c` strips the multipart framing while streaming, and `ota.c` writes the file into the other partition,
  writing only the `PT_LOAD` segments that land in flash, byte for byte. That is the same data as `server.bin`.
  The partition's first sector is erased when the upload starts and written last, so an interrupted upload never
  leaves a bootable image.
- Before rebooting, the firmware asks the bootrom (`rom_pick_ab_partition`) whether it would boot the new image,
  so an image that isn't a valid RP2350 executable is rejected without a reboot.
- The board then does a "flash update" reboot (`rom_reboot` with `REBOOT2_FLAG_REBOOT_TYPE_FLASH_UPDATE`), the
  same reboot `picotool load -x` uses.

### Source files

| File | Contents |
| --- | --- |
| `server.c` | `main()`, Wi-Fi, and the web page: SSI handler for `status.json`/`upload.json`, multipart parsing and the httpd POST callbacks |
| `ota.h` | The update API used by `server.c` |
| `ota.c` | RP2350 partitions, flash writes, ELF parsing, TBYB/watchdog rollback, and the trial/confirm flow |
| `html/` | The pages, compiled into the firmware by `pico_set_lwip_httpd_content` |
| `pt.json` | The A/B partition table |

### Rollback

Images are built with `PICO_CRT0_IMAGE_TYPE_TBYB=1` ("try before you buy"). After the update reboot, the new
image runs once on trial:

- `ota_boot_init()` (called first thing in `main()`) arms an 8 s watchdog, and a low-priority task feeds it for
  at most 120 s (`OTA_TRIAL_DEADLINE_MS` in `ota.c`).
- `main_task` retries the Wi-Fi join (30 s per attempt) until it succeeds. Right after the update reboot the
  access point may still hold the old association and time out the first attempt.
- Once Wi-Fi has connected and httpd is listening, `main_task` calls `ota_confirm()`, which calls
  `rom_explicit_buy()` to make the image permanent and stops the watchdog.
- If that never happens (crash, hang, wrong Wi-Fi credentials, a starved low-priority task), the watchdog resets
  the chip. The image was never bought, so the bootrom boots the previous image instead.
- Watchdog scratch register 0/1 records which partition the update went to. After a watchdog reset, `last_update` in
  `http://<board IP>:8080/status.json` shows `applied` or `rolled back`.

A firmware without the rollback code (or not built with TBYB) can still be uploaded, but it can't be rolled back.

### One-time setup (partition table)

With the board in BOOTSEL mode:

```
cmake --build build --target partition_table        # creates build/pt.uf2
build/_deps/picotool/picotool erase -a              # optional: start from clean flash
build/_deps/picotool/picotool load build/pt.uf2
build/_deps/picotool/picotool reboot -u             # back into BOOTSEL so the bootrom loads the new table
cmake --build build --target run                    # picotool puts server.elf into partition A
```

After this, upload `build/server.elf` from the web page, or with `curl` (same as submitting the form):

```
curl -F file=@build/server.elf http://<board IP>:8080/upload
curl http://<board IP>:8080/status.json    # after the reboot: check last_update
```

USB flashing (`--target run`) also still works, because
picotool writes into the partition the bootrom picks.

If you change the partition table, run the `partition_table` target and these steps again.
