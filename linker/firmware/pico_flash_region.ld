/* The firmware is started by the bootloader and is linked to run from 64 KiB into flash.
   The first 32 KiB are taken by the bootloader, followed by the image header sector. */
FLASH(rx) : ORIGIN = 0x10000000 + 64k, LENGTH = 2048k - 64k
