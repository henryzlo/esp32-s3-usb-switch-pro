# Liminal Switch

The ESP32-S3 presents a wired Nintendo Switch Pro Controller on its native USB port. Python sends full controller states to the board over a custom Bluetooth LE service named **Liminal Switch**. In normal use the Switch dock powers the board over that same USB cable, and the Mac’s COM cable can be unplugged.

## Install the Python SDK

For an application with Python 3.10 or later, install the SDK in its environment:

```sh
python -m pip install 'liminal-switch @ git+https://github.com/henryzlo/esp32-s3-usb-switch-pro.git@v1.1.0'
python -m liminal_switch
```

The second command checks the BLE connection and USB handshake. Add `A` to send a tap. The SDK requires a board running the matching BLE firmware.

**Upgrading from the serial version** — This firmware uses COM for flashing and debugging only. Applications using the 19,200-baud protocol need a BLE adapter or the [previous serial firmware and instructions](https://github.com/henryzlo/esp32-s3-usb-switch-pro/tree/b881fcc). Stick Y increases upward in the SDK and downward in the old serial protocol.

## Set up and try A

1. Verify that the exact board and revision support simultaneous power from the COM and native USB ports before connecting both hosts. Espressif documents that arrangement for its [ESP32-S3-DevKitC-1 v1.0](https://documentation.espressif.com/esp-dev-kits/en/latest/esp32s3/esp32-s3-devkitc-1/user_guide_v1.0.html) and [v1.1](https://documentation.espressif.com/esp-dev-kits/en/latest/esp32s3/esp32-s3-devkitc-1/user_guide_v1.1.html). Check the actual board maker’s documentation for other versions.
2. In **System Settings → Controllers and Sensors**, turn on [Pro Controller Wired Communication](https://www.nintendo.com/en-gb/Support/Troubleshooting/How-to-Enable-Disable-Pro-Controller-Wired-Communication-1516284.html). Put the Switch in its powered dock and connect a USB data cable from the dock to the board’s **native USB** port.
3. For a local checkout on the Mac, create the Python environment if needed:

   ```sh
   python3 -m venv .venv
   .venv/bin/python -m pip install -r requirements.txt
   ```

4. With the firmware installed, run this from a Terminal with Bluetooth permission. Put the Switch on its **Test Input Devices → Test Controller Buttons** screen to see the A press.

   ```sh
   .venv/bin/python liminal_switch.py A
   ```

Running the command without buttons checks the Bluetooth connection and USB handshake. Run it with `L R` to tap both buttons together. Bluetooth discovery happens inside the Python program. If macOS requests Bluetooth access, grant it in **System Settings → Privacy & Security → Bluetooth** for the app running Python.

The N8R2 board tested here identifies its COM bridge as WCH USB Single Serial (USB ID `1a86:55d3`). Espressif’s documented DevKitC-1 uses a different bridge, and the power circuit for this board variant remains unverified. Use COM by itself for flashing, then disconnect COM before connecting the native USB port to the dock.

## Python interface

```python
import asyncio

from liminal_switch import NintendoSwitchController, Button, DPad


async def main():
    async with NintendoSwitchController() as controller:
        await controller.tap(Button.A)
        await controller.press(Button.ZR)
        await controller.tap(Button.X, Button.L, duration=0.15)
        await controller.release(Button.ZR)
        await controller.set_dpad(DPad.UP_RIGHT)
        await asyncio.sleep(0.2)
        await controller.set_dpad(DPad.CENTER)
        await controller.set_left_stick(1, 0)
        await controller.set_right_stick(0, -1)
        await asyncio.sleep(0.2)
        await controller.set_sticks(left=(0.6, 0), right=(0, -0.5))
        await asyncio.sleep(0.3)
        await controller.neutral()


asyncio.run(main())
```

The public SDK exports `NintendoSwitchController`, `Button`, and `DPad`. Version 1.1 works with the 1.0 BLE firmware. Existing code can still import `SwitchProController` as a deprecated alias and use `set_dpad(Button.UP, Button.RIGHT)`.

Use `set_dpad()` to replace the held direction. For a temporary direction or a chord, use `await controller.tap(DPad.UP_RIGHT, Button.A)`. The eight directions are `UP`, `UP_RIGHT`, `RIGHT`, `DOWN_RIGHT`, `DOWN`, `DOWN_LEFT`, `LEFT`, and `UP_LEFT`.

Use `Button.L_STICK` and `Button.R_STICK` to click the sticks. Pass multiple buttons or combine them with `|` to send a chord in one write. A tap preserves buttons already held.

### Holding and moving sticks

A stick **stays where you set it** while the connection is active. Each axis ranges from `-1` to `1`. Positive X is right and positive Y is up. Use `(0, 0)` to center one stick. Calling `neutral()` releases every control.

Within the async controller session, hold right for a second and then sweep through center to the left:

```python
await controller.set_left_stick(1, 0)
try:
    await asyncio.sleep(1)
    for step in range(1, 21):
        await controller.set_left_stick(1 - step / 10, 0)
        await asyncio.sleep(0.03)
finally:
    await controller.set_left_stick(0, 0)
```

Each call sends one position. The sweep duration includes Bluetooth write time. Use `await asyncio.sleep()` so the SDK can keep refreshing held inputs. Blocking the event loop with `time.sleep()` can trigger the firmware timeout.

`set_left_stick(x, y)` and `set_right_stick(x, y)` preserve the other stick and held buttons. Use `set_sticks(left=(0.5, 0), right=(0, -1))` to move both at once.

Context exit sends neutral and disconnects. The board also clears its input state on BLE disconnect and after 350 ms without a valid state write, with Python refreshing the state every 75 ms. The custom BLE service accepts one nearby client at a time and does not require pairing.

On the physical Switch, the button test showed the face buttons, shoulders, triggers, Plus/Minus, D-pad directions, and both stick clicks. The stick test showed both analog sticks moving in the expected direction and centering on release. HOME and Capture also worked. The ESP32-S3 reported neutral after state writes stopped while BLE and USB stayed connected. These checks ran with the dock powering the board and COM unplugged.

## Build and reflash

Use [ESP-IDF 5.5](https://docs.espressif.com/projects/esp-idf/en/v5.5/esp32s3/get-started/index.html). The build defaults match the 8 MB flash of the DevKitC-1 N8R2 and fetch the dependencies recorded in `firmware/dependencies.lock`. From this project directory:

```sh
source ~/esp/esp-idf/export.sh
idf.py -C firmware build
ls /dev/cu.*
```

Use the board’s **COM / UART** port on the Mac. Substitute its actual port below. Leave native USB unplugged for flashing if dual-port power is unverified. To back up the existing flash before the first flash:

```sh
mkdir -p backups
python -m esptool --chip esp32s3 --port /dev/cu.YOUR_PORT flash_id
python -m esptool --chip esp32s3 --port /dev/cu.YOUR_PORT read_flash 0 ALL backups/original-flash.bin
shasum -a 256 backups/original-flash.bin
```

Use a new backup filename for each board. If automatic bootloader entry fails, hold **BOOT**, briefly press **RESET**, then release **BOOT** and retry. Build and flash through the same COM port:

```sh
idf.py -C firmware -p /dev/cu.YOUR_PORT flash
idf.py -C firmware -p /dev/cu.YOUR_PORT monitor
```

Exit the monitor with **Ctrl+]**. The UART logs report BLE advertising, USB mount, and completion of the controller handshake. For the standalone check, unplug COM and connect native USB to the dock, then run the A test while the dock alone powers the board.

If esptool reports a checksum error during the serial transfer, this board’s bridge worked with smaller packets and the esptool 4.13 tool bundled with ESP-IDF on this Mac:

```sh
# Back up before flashing, from the project directory.
python firmware/serial_flash.py --chip esp32s3 --port /dev/cu.YOUR_PORT --baud 230400 \
  read_flash 0 0x800000 backups/original-flash.bin --no-progress

# Reflash after building.
(cd firmware/build &&
  python ../serial_flash.py --chip esp32s3 --port /dev/cu.YOUR_PORT --baud 230400 \
    write_flash @flash_args)
```

## USB implementation

[SwitchProControllerEsp32S3](https://github.com/churunfa/SwitchProControllerEsp32S3) helped establish the board and USB arrangement. The firmware uses [ESPP Switch Pro](https://components.espressif.com/components/espp/switch_pro/versions/1.5.1) for USB identity, calibration, handshake, and HID reports. [ESP-IDF NimBLE](https://docs.espressif.com/projects/esp-idf/en/v5.5/esp32s3/api-reference/bluetooth/nimble/index.html) handles BLE and [Bleak](https://bleak.readthedocs.io/en/stable/) provides the Python transport.
