"""Run ESP-IDF's esptool with small packets for the board's USB serial bridge."""

import struct
import sys

import esptool
from esptool.targets.esp32s3 import ESP32S3ROM, ESP32S3StubLoader


def main():
    # This bridge truncated longer transfers on macOS. Keep the original
    # esptool read/write and integrity checks, with smaller transfer sizes.
    ESP32S3ROM.ESP_RAM_BLOCK = 32
    ESP32S3StubLoader.FLASH_WRITE_SIZE = 32
    original_read_flash = ESP32S3StubLoader.read_flash

    def read_flash(loader, offset, length, progress_fn=None):
        original_size = loader.FLASH_SECTOR_SIZE
        original_check_command = loader.check_command

        def check_command(description, opcode, data):
            if opcode == loader.ESP_READ_FLASH:
                start, amount, block_size, _ = struct.unpack("<IIII", data)
                data = struct.pack("<IIII", start, amount, block_size, 1)
            return original_check_command(description, opcode, data)

        loader.FLASH_SECTOR_SIZE = 256
        loader.check_command = check_command
        try:
            return original_read_flash(loader, offset, length, progress_fn)
        finally:
            loader.FLASH_SECTOR_SIZE = original_size
            loader.check_command = original_check_command

    ESP32S3StubLoader.read_flash = read_flash
    esptool.main(sys.argv[1:])


if __name__ == "__main__":
    main()
