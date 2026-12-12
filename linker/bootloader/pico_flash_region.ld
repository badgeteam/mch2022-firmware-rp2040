/* The bootloader occupies the first 32 KiB of flash (including boot2).
   The image header lives at 32 KiB and the firmware starts at 64 KiB. */
FLASH(rx) : ORIGIN = 0x10000000, LENGTH = 32k
