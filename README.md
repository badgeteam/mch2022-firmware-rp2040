# MCH2022 badge RP2040 firmware

This firmware implements a co-processor firmware which makes the RP2040 function as both a dual USB to serial converter and an I2C slave device
which allows the ESP32 to read button states and control things like the FPGA control signals and the SAO GPIOs.

## SDK version

This firmware requires pico-sdk version 2.0.0 or newer, it has been verified to build using pico-sdk version 2.3.1.

Older releases of this firmware were built using pico-sdk version 1.3.1 and 1.5.1, those versions are no longer supported.

## How to build
1. [Set up the Pico SDK](https://datasheets.raspberrypi.com/pico/getting-started-with-pico.pdf#page=7) and try to [compile an example](https://datasheets.raspberrypi.com/pico/getting-started-with-pico.pdf#page=9) to check whether it's set up correctly
2. Point `PICO_SDK_PATH` at the SDK (an absolute path), or set `PICO_SDK_FETCH_FROM_GIT=1` (and optionally `PICO_SDK_FETCH_FROM_GIT_TAG=2.3.1`) to let CMake download it
3. Run `make build` to build the firmware, `make flash` to flash or `make` to build & flash

If you're getting compilation errors, make sure you have the newest version of all toolchain components and run `make clean` before retrying.

`make debug` builds the firmware without the bootloader, linked to run on its own (for example when loaded with a debugger). To get debug messages from the bootloader over USB, configure the build with `-DBOOTLOADER_DEBUG=ON`.

## License information

The included bootloader is based on [RP2040 serial bootloader](https://github.com/usedbytes/rp2040-serial-bootloader) by Brian Starkey, licensed under BSD-3-Clause license.

The I2C peripheral function is based on [pico_i2c_slave](https://github.com/vmilea/pico_i2c_slave) by Valentin Milea, MIT license.

The NEC infrared transmitter library is [rpi-pico-nec-ir-transmit-pio](https://github.com/mjcross/rpi-pico-nec-ir-transmit-pio) by mjcross, licensed under BSD-3-Clause license.

The USB descriptor is based on the example from the tinyusb library by Ha Thach licensed under MIT license.

The makefile has been provided by Jana Marie Hemsing under MIT license.

The other parts of the firmware are original work by [Renze Nicolai (Nicolai Electronics)](https://nicolaielectronics.nl) licensed under MIT license.

## Debugging

You need the Raspberry Pi supplied version of openocd and a Raspberry Pi Pico flashed with the Picoprobe firmware hooked up to the SWD interface of the badge for this to work.


### Running OpenOCD

```
openocd -f interface/picoprobe.cfg -f target/rp2040.cfg -s tcl
```

### Running GDB

```
arm-none-eabi-gdb build/rp2040_firmware.elf
```

### Connecting GDB to OpenOCD

(on the GDB prompt)

```
target extended-remote :3333
```

### Loading firmware, resetting the RP2040 and starting the firmware

```
load
monitor reset init
continue
```
