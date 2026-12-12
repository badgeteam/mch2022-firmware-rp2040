# pico-sdk 2.x port and code review

This report covers two things:

1. The changes made so the firmware builds with the current pico-sdk.
2. Bugs and improvements found while reviewing the code. These have **not** been fixed. They are listed here so they can be decided on one by one.

Line numbers refer to the source tree as it is after the port.

## 1. Changes made for pico-sdk 2.x

Build environment used: pico-sdk 2.3.1 (TinyUSB 0.18.0), arm-none-eabi-gcc 16.2.0, CMake 4.4.3.

Result: `make clean build` (Release) and `make clean debug` both succeed with no compiler, linker or CMake warnings. The UF2 is generated as before.

| Change | Why |
| --- | --- |
| `bootloader/main.c` `jump_to_vtor()`: load the stack pointer and reset vector into registers, then do `msr msp` and `bx` in a single `asm` statement. | This was the build error. The `"g"` constraint let GCC pass a memory operand to `msr`, which only accepts a register (`Error: ... msr msp,[r3]`). One asm block also guarantees that nothing touches the stack between switching MSP and jumping. |
| Deleted `firmware.ld` and `bootloader/bootloader.ld`. They are replaced by the SDK's own linker scripts plus small overrides in `linker/`. | The old scripts were copies of the SDK 1.x scripts. SDK 2.x warned about them: no `KEEP` for `.stack` and `.heap`, which forced `PICO_CRT0_ALLOCATE_SPACERS=0`. They also lacked sections that SDK 2.x expects, such as `.tdata`/`.tbss`, `__emutls_array_*` and `.persistent_data`. The overrides only change what this project actually customises. |
| `linker/bootloader/pico_flash_region.ld` | The bootloader keeps the `copy_to_ram` layout, limited to the first 32 KiB of flash. |
| `linker/firmware/pico_flash_region.ld` and `linker/firmware/section_boot2.incl` | The firmware keeps the `default` layout, linked at `0x10010000` with no boot2 of its own. This is only used for Release. Debug builds still link standalone, as before. |
| `CMakeLists.txt`: `set(PICO_NO_PICOTOOL 1)` | Without picotool 2.x installed, SDK 2.x downloads and compiles picotool from GitHub during every clean configure, and prints a warning. Picotool is only used to make the per-target UF2s, and nothing uses those: `genuf2.py` builds `mch2022.uf2`. A side benefit is that the build no longer needs network access. `make flash` still uses the system picotool. |
| `CMakeLists.txt`: minimum CMake 3.13 and minimum SDK 2.0.0. | SDK 2.x requires CMake 3.13. The linker override mechanism used above only exists in SDK 2.x. |
| `uart_task.c` and `i2c_peripheral.c`: the `#ifdef NDEBUG` blocks that compared `absolute_time_t` directly or through `._private_us_since_boot` now use `absolute_time_diff_us()`. | In SDK 2.x, `absolute_time_t` is a plain `uint64_t` in Debug builds as well, so `make debug` failed to compile. `absolute_time_diff_us()` works with both representations. |
| `Makefile`: `INSTALL_PREFIX := $(CURDIR)` and `$(INSTALL_PREFIX)`. | `$PWD` and `$INSTALL_PREFIX` are not valid Make syntax. They expanded to `WD` and `NSTALL_PREFIX`, so CMake received `-DCMAKE_INSTALL_PREFIX=NSTALL_PREFIX`. |
| `README.md`: SDK version note. | Documents the new minimum SDK version. |

### Verification

- **Bootloader:** `rp2040_bootloader.bin` is byte-identical to the build with the old linker script, except for one word. `__bss_start__` is now 4 bytes lower, so BSS clearing starts at the empty `.tbss` section. This is harmless.
- **Firmware:** the vector table is still at `0x10010000`, with initial SP `0x20042000`. There is no boot2. The binary is the same size (29912 bytes) as with the old script. The contents differ because SDK 2.x places the init arrays in flash instead of RAM.
- **Not tested on hardware.** Before releasing, check at least the following:
  - booting through the bootloader from the combined UF2;
  - a firmware update through the bootloader UART protocol from the ESP32;
  - both CDC ports and WebUSB;
  - the I2C register interface;
  - entering ESP32 download mode with esptool;
  - IR and WS2812 output.

### Remaining output that is not from this project

On every clean configure, CMake 4.x prints one line:

```
The --no-warn-unused-cli option is deprecated.  Use -Wno-unused-cli instead.
```

It comes from the nested CMake run that the SDK uses to build `pioasm` (`$PICO_SDK_PATH/tools/Findpioasm.cmake`). It is not a warning about this project, and the project cannot avoid it without patching the SDK. It goes away if a matching `pioasm` is installed system-wide, or when the SDK stops passing that flag.

## 2. Bugs found (not fixed)

### High

**2.1 WS2812 output can hang the RP2040 permanently.**
`ws2812_put()` (`ws2812.c:18`) uses `pio_sm_put_blocking()`.
- If the ESP32 writes `WS2812_TRIGGER` while `WS2812_MODE` is 0 (the default after boot, or after disabling), the state machine is not running and the TX FIFO never drains. Once the TX FIFO is full (4 words, or 8 if the output was enabled before), the main loop blocks forever. A single trigger with a length of 5 or more (up to 10 is allowed, see `i2c_peripheral.c:245-253`) is enough.
- At that point USB CDC, WebUSB and I2C all stop working, and there is no watchdog to recover. Only a power cycle helps.
- Fix: track the enabled state and ignore the trigger when disabled. Alternatively, use `pio_sm_is_tx_fifo_full()` with a non-blocking put.

**2.2 The `GPIO_IN` register (2) is never updated.**
`i2c_task()` computes `gpio_in_value` from the SAO and PROTO pins (`i2c_peripheral.c:297-300`), but never stores it. The ESP32 always reads 0. Fix:

```c
i2c_registers.registers[I2C_REGISTER_GPIO_IN] = gpio_in_value;
```

`-Wall` reports this as `-Wunused-but-set-variable`.

**2.3 After a download-mode reset, the ESP32 boot pin is never released.**
In `uart_task()` (`uart_task.c:239-248`), the outer `if` already requires `esp32_reset_active`, so the inner `if (esp32_reset_active)` is always true. The `else` branch, which releases `ESP32_BL_PIN`, is dead code.
- After `esp32_reset(true)`, GPIO0 of the ESP32 stays pulled low until the next normal reset.
- This works with esptool's default `--after hard_reset`, but not with `--after no_reset` or with a WebUSB flasher that does not reset afterwards.
- The code looks like an unfinished two-phase sequence: release EN, wait, then release BL. It needs a separate state variable.

### Medium

**2.4 The bootloader ERASE command can erase the bootloader itself.**
`handle_erase()` checks `addr + size >= FLASH_ADDR_MAX` (`bootloader/main.c:362`), and this sum can overflow. For example, `addr = 0x10008000, size = 0xF0000000` passes the check. `flash_range_erase()` then wraps around the flash chip and erases the bootloader. Recovery is only possible through BOOTSEL.
- Fix: use `size > FLASH_ADDR_MAX - addr`.
- The same `>=` is also an off-by-one, in `handle_erase()` and in `size_write()` (`:381`). It rejects the last sector or page of flash.

**2.5 `genuf2.py` pads the binaries wrongly.**
`flashPad()` (`genuf2.py:27`) appends `len % 256` zero bytes instead of `(-len) % 256`.
- Example: the 29912-byte firmware becomes 30128 bytes, which is not a multiple of 256.
- The header's size and CRC cover the padded length. This only works because the `.bin` length happens to be a multiple of 4.
- If the length were not a multiple of 4, the bootloader's CRC (`calc_crc32()` works on whole words) would never match. The bootloader would refuse to start the firmware, and `SEAL` would reject the size.
- The usage message on line 49 is also missing `.format(sys.argv[0])`.

**2.6 The UART bridge can lose data.**
- The UARTs are polled, and their RX FIFO is only 32 bytes deep. `uart_write_blocking()` is used for the USB→UART direction (`uart_task.c:230,235`, `webusb_task.c:60,62`). Writing 256 bytes at 115200 baud blocks for about 22 ms, and meanwhile the *other* UART's RX FIFO overflows after about 3 ms. `i2c_task()` also adds latency.
- The return values of `tud_cdc_n_write()` (`uart_task.c:77`) and `tud_vendor_n_write()` (`:199,220`) are ignored. When the USB FIFO is full, bytes are silently dropped.
- Suggested fix: interrupt- or DMA-driven UART RX into ring buffers, and only read from the USB FIFOs as much as the UART TX side can take.

**2.7 The WebUSB "connected" state can get stuck.**
`webusb_*_status` is only changed by control request `0x22` (`webusb_task.c:116`). If a web page is closed or crashes without clearing the status, all data keeps going to the vendor interface and the CDC console stays silent. This lasts until the page reconnects or the RP2040 is reset. Unplugging USB does not help, because the badge can run from battery and `tud_umount_cb()` (`main.c:90`) does not clear the status. Clear it on unmount, and possibly on suspend.

**2.8 Data shared between the I2C ISR and the main loop has no `volatile` or barriers.**
`i2c_registers`, `interrupt_target` and `interrupt_clear` (`i2c_peripheral.c:30-48`) are written from the I2C ISR and read and modified in the main loop.
- It works today only because function calls act as compiler barriers.
- There are also read-modify-write races, for example `registers[INTERRUPT1] |= ...` and `modified[reg] = false` after handling. A transfer can start between the `i2c_slave_transfer_in_progress()` check and these writes, and then a register write is lost.
- Fix: mark the shared state `volatile`, and briefly disable the I2C IRQ around the dispatch.

**2.9 The esptool reset detector never resets its state.**
`esp32_reset_state` (`uart_task.c:297-310`) only goes back to 0 inside `esp32_reset()`.
- Partial DTR/RTS sequences from unrelated terminal programs accumulate. A later toggle can complete the sequence and unexpectedly reset the ESP32 into download mode.
- Fix: reset the state when an unexpected combination arrives, or after a timeout.

### Low

**2.10 Wrong array in `setup_i2c_registers()`.**
The loop over `i2c_controlled_gpios` calls `gpio_set_input_enabled(input1_gpios[index], true)` (`i2c_peripheral.c:106`). This is a copy-paste error: it should use `i2c_controlled_gpios[index]`. It is harmless today, because `gpio_init()` already enables the input buffer. `pico_unique_board_id_t id;` (`:100`) is unused.

**2.11 Bootloader I2C register reads go out of bounds.**
`registers` has 4 entries (`bootloader/i2c_peripheral.c:29`), but the register address is incremented without limit (`:52,57`). Reading from register address 4 and up returns whatever RAM follows. Clamp the address, or return 0 for addresses ≥ 4. The `BL_CTRL` register can be written, but `i2c_bl_get_ctrl()` (`:69`) is never called.

**2.12 `image_header_ok()` checks the CRC before validating the header.**
- `image_header_ok()` (`bootloader/main.c:427`) runs a DMA CRC over `hdr->vtor` / `hdr->size` before checking that these are sensible.
- A corrupt header, for example a valid-looking vtor with a huge size, makes the DMA read through XIP aliases, SSI and peripheral registers. That has side effects and can take a long time.
- Validate first: `vtor` inside the application flash area, and `size` no larger than the remaining flash.
- The reset vector check on line 442 should use `>=`, not `>`.

**2.13 Bootloader commands do not validate addresses.**
The `READ`, `CSUM` and `CRCC` commands still have `TODO: Validate address` (`bootloader/main.c:238,264,309`). An unmapped address causes a HardFault, and the bootloader then hangs until it is reset.

**2.14 SYNC detection drops a byte after a mismatch.**
`state_wait_for_sync()` (`bootloader/main.c:576`) does not re-check the mismatched byte against the first sync byte. A stream like `SSYNC` is therefore not recognised. Hosts that repeat `SYNC` hide this problem.

**2.15 Watchdog scratch magic values are never cleared.**
Neither the bootloader-entry magic (`bootloader/main.c:662`) nor the crash magic (`main.c:44-46`) is cleared after it is read. A crash therefore stays reported after later watchdog reboots, until a power cycle. A bootloader session ended with `GOGO` instead of `BOOT` also leaves the entry magic set.

**2.16 A baud rate of 0 is not rejected.**
WebUSB request `0x24` with `wValue == 0` (`webusb_task.c:133,137`), or a CDC host sending 0, reaches `uart_set_baudrate(uart, 0)` (`uart_task.c:168`). That divides by zero, because parameter assertions are disabled in Release builds. Ignore requests with a rate of 0.

**2.17 CDC line coding starts with `stop_bits = 1`.**
`uart_task.c:54,66,73` initialise `stop_bits` to 1. In the CDC encoding that means 1.5 stop bits, while 0 means 1 stop bit. It is harmless today, but causes an unnecessary UART reconfiguration on the first host request.

**2.18 Type-punned accesses to the register array.**
`(uint32_t*)` and `(uint16_t*)` casts into `i2c_registers.registers` (`i2c_peripheral.c:250,341,349,358`) are undefined behaviour in C. Register 11 (VUSB) is even at an odd offset. This works only because GCC can see the static object and aligns it, so it uses byte stores where needed. Use `memcpy()` or explicit byte shifts.

**2.19 `lcd.c` assumes a 125 MHz system clock.**
`pwm_set_freq_duty()` hard-codes the clock (`lcd.c:19`); use `clock_get_hz(clk_sys)` instead. In addition, a level of `wrap` (`:27`) gives 99.998% duty, not 100%; full on needs `wrap + 1`.

**2.20 The "Get firmware version" request passes a pointer to a stack variable.**
The vendor request `0x27` (`webusb_task.c:154`) passes a stack variable to `tud_control_xfer()`. It works because TinyUSB copies transfers of up to 64 bytes immediately, but a `static const` would be safer.

**2.21 Reset lock semantics (please confirm).**
When `RESET_LOCK` is set, the esptool sequence still resets the ESP32, into normal mode (`uart_task.c:301-305`). If the lock is meant to protect a running app from being interrupted, the lock does not do that.

**2.22 CDONE changes never raise an interrupt.**
Between button polls, CDONE is written straight into `INPUT1` without updating `INTERRUPT1`. Because of that, the 30 ms poll never sees a CDONE change either. This may be intentional (see commit 12051d9). Note also that bit 5 reports the *inverted* CDONE level.

## 3. Suggested improvements

- **Enable the hardware watchdog in the firmware.** Call `watchdog_enable()` and `watchdog_update()` in the main loop. Any hang, such as 2.1, is currently permanent. `watchdog_caused_reboot()` can feed the crash/debug register.
- **Pin the pico-sdk version in CI.** Both workflows check out `raspberrypi/pico-sdk` at its default branch (`.github/workflows/ci-build.yml:45`, `cd-release.yml:35`). Add `ref: 2.3.1` so that SDK releases cannot silently break or change release builds.
- **Turn on warnings for the project's own code.** The firmware is built without `-Wall`, and the bootloader uses the legacy `COMPILE_FLAGS` property. Use `target_compile_options()` with `-Wall -Wextra` on the project sources only, not on the SDK sources. A trial run with `-Wall -Wextra` found 2.2 and the unused variable in 2.10, plus unused parameters, missing `(void)` prototypes and sign-compare issues.
- **Generate the PIO header into the build directory.** Drop `OUTPUT_DIR ${CMAKE_CURRENT_LIST_DIR}/generated` (`CMakeLists.txt:85`). The `generated/` handling in the Makefile can then be removed.
- **Settle how the SDK is found.** `pico_sdk_import.cmake` is an outdated, unused copy. `CMakeLists.txt:20` includes `$ENV{PICO_SDK_PATH}/pico_sdk_init.cmake` directly. Either use the current `pico_sdk_import.cmake` from the SDK, which also supports `PICO_SDK_FETCH_FROM_GIT`, or delete it.
- **Bootloader size.** `pico_enable_stdio_usb(${BOOTLOADER} 1)` (`CMakeLists.txt:68`) is only needed when `DEBUG` is defined in `bootloader/main.c`.
- **Modernise the TinyUSB configuration.**
  - `CFG_TUSB_RHPORT0_MODE` (`tusb_config.h:60`) is the legacy style; use `CFG_TUD_ENABLED` / `BOARD_TUD_RHPORT` and `tud_init()`.
  - `CFG_TUD_VENDOR_EP_BUFSIZE` and the HID/MSC settings are unused.
  - `tud_vendor_control_complete_cb()` (`webusb_task.c:166`) is no longer called by TinyUSB 0.18.
  - The WebUSB bulk endpoints use 32-byte packets (`usb_descriptors.c:127-128`); 64 bytes would roughly double throughput.
- **Remove dead declarations and code.**
  - `on_esp32_uart_rx`, `on_fpga_uart_rx`, `stdio_usb_init_cdc2`, `wake_up_esp32` and `send_interrupt_to_esp32` (`uart_task.h`), and `lcd_mode` (`lcd.h:7`), are declared but never defined.
  - The `REPORT_ID_*` enum in `usb_descriptors.h`, `UART_*_BAUDRATE` in `hardware.h` (the FPGA one says 9600 but 115200 is used), the `== -1` checks in `nec_transmit.c:33,45` (unreachable, because `pio_claim_unused_sm(..., true)` panics) and the unused `WS2812_SPEED` and `ADC_TRIGGER` registers are dead.
  - `ws2812.c` does not include its own header.
- **Minor tidy-ups.**
  - `i2c_slave.c:200` uses `I2C_IC_RAW_INTR_STAT_TX_ABRT_BITS` in an interrupt *mask*. It has the same value, but should be `I2C_IC_INTR_MASK_M_TX_ABRT_BITS`.
  - The comment "I2C0: system I2C bus" in `hardware.h` refers to `i2c1`.
  - The bootloader comment "can be entered in three ways" lists two.
  - The second `// 136-143` comment (`i2c_peripheral.h:208`) should read `144-151`.
- **Bump `FW_VERSION` once the SDK 2.x build has been tested on hardware.** The ESP32 firmware can then tell the builds apart.
