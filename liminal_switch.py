"""Async Bluetooth client for a Liminal Switch controller."""

import argparse
import asyncio
from enum import Enum, IntFlag
import math
import struct
import warnings

from bleak import BleakClient, BleakScanner
from bleak.exc import BleakError

__all__ = ["NintendoSwitchController", "Button", "DPad"]

_DEVICE_NAME = "Liminal Switch"
_SERVICE_UUID = "397fe401-a65d-4d98-aafa-5174ab81d29b"
_INPUT_UUID = "397fe402-a65d-4d98-aafa-5174ab81d29b"
_STATUS_UUID = "397fe403-a65d-4d98-aafa-5174ab81d29b"
_STATE = struct.Struct("<BI4h")
_VERSION = 1
_KEEPALIVE = 0.075
_WRITE_TIMEOUT = 0.2


class Button(IntFlag):
    A = 1 << 0
    B = 1 << 1
    X = 1 << 2
    Y = 1 << 3
    L = 1 << 4
    R = 1 << 5
    ZL = 1 << 6
    ZR = 1 << 7
    MINUS = 1 << 8
    PLUS = 1 << 9
    L_STICK = 1 << 10
    R_STICK = 1 << 11
    HOME = 1 << 12
    CAPTURE = 1 << 13
    UP = 1 << 14
    DOWN = 1 << 15
    LEFT = 1 << 16
    RIGHT = 1 << 17


class DPad(Enum):
    """A centered D-pad or one of its eight possible directions."""

    CENTER = Button(0)
    UP = Button.UP
    UP_RIGHT = Button.UP | Button.RIGHT
    RIGHT = Button.RIGHT
    DOWN_RIGHT = Button.DOWN | Button.RIGHT
    DOWN = Button.DOWN
    DOWN_LEFT = Button.DOWN | Button.LEFT
    LEFT = Button.LEFT
    UP_LEFT = Button.UP | Button.LEFT


_VALID_DIRECTIONS = {direction.value for direction in DPad}
_DPAD = Button.UP | Button.DOWN | Button.LEFT | Button.RIGHT


def _mask(buttons):
    result = Button(0)
    for button in buttons:
        if isinstance(button, DPad):
            button = button.value
        if not isinstance(button, Button) or int(button) & ~0x3FFFF:
            raise ValueError(f"Invalid controller button: {button!r}")
        result |= button
    return result


def _axis(value):
    if not -1 <= value <= 1:
        raise ValueError("Stick axes must be between -1 and 1")
    return round(value * 32767)


class NintendoSwitchController:
    """Use as an async context manager to connect, send inputs, and disconnect."""

    def __init__(self, name=_DEVICE_NAME, *, address=None, scan_timeout=10.0):
        self.name = name
        self.address = address
        self.scan_timeout = scan_timeout
        self._client = None
        self._heartbeat = None
        self._failure = None
        self._lock = asyncio.Lock()
        self._buttons = Button(0)
        self._axes = (0, 0, 0, 0)
        self._taps = {}

    async def __aenter__(self):
        await self.connect()
        return self

    async def __aexit__(self, *exc):
        await self.disconnect()

    async def connect(self):
        """Discover the BLE service and start a new, neutral session."""
        async with self._lock:
            if self._client is not None:
                self._connected_client()
                return
            self._failure = None
            self._reset_state()

            def matches(device, advertisement):
                if self.address:
                    return device.address.casefold() == self.address.casefold()
                return (advertisement.local_name or device.name) == self.name

            device = await BleakScanner.find_device_by_filter(
                matches, timeout=self.scan_timeout, service_uuids=[_SERVICE_UUID]
            )
            if device is None:
                raise ConnectionError(f"Could not find {self.address or self.name} over Bluetooth LE")
            client = BleakClient(device, services=[_SERVICE_UUID], timeout=self.scan_timeout)
            try:
                await client.connect()
                self._client = client
                await self._send()
            except BaseException:
                self._client = None
                if client.is_connected:
                    await client.disconnect()
                raise
            self._heartbeat = asyncio.create_task(self._keepalive())

    async def disconnect(self):
        """Request neutral input, then close the BLE link."""
        async with self._lock:
            client = self._client
            self._reset_state()
            if self._heartbeat is not None:
                self._heartbeat.cancel()
                await asyncio.gather(self._heartbeat, return_exceptions=True)
                self._heartbeat = None
            try:
                if client and client.is_connected:
                    if self._failure is None:
                        try:
                            await self._send()
                        except Exception:
                            pass  # The firmware also clears on link loss and timeout.
                    await client.disconnect()
            finally:
                self._client = None
                self._failure = None

    def _reset_state(self):
        self._buttons = Button(0)
        self._axes = (0, 0, 0, 0)
        self._taps.clear()

    def _connected_client(self):
        if self._failure is not None:
            raise ConnectionError("Controller link failed. Disconnect and reconnect.") from self._failure
        if self._client is None or not self._client.is_connected:
            raise ConnectionError("Controller is disconnected")
        return self._client

    async def _send(self):
        client = self._connected_client()
        buttons = self._buttons
        for chord in self._taps.values():
            buttons |= chord
        try:
            await asyncio.wait_for(
                client.write_gatt_char(
                    _INPUT_UUID, _STATE.pack(_VERSION, int(buttons), *self._axes), response=True
                ),
                timeout=_WRITE_TIMEOUT,
            )
        except (Exception, asyncio.CancelledError) as error:
            # Stop refreshing this session after an uncertain write.
            self._failure = error
            self._reset_state()
            raise

    async def _keepalive(self):
        try:
            while True:
                await asyncio.sleep(_KEEPALIVE)
                async with self._lock:
                    await self._send()
        except asyncio.CancelledError:
            return
        except Exception as error:
            self._failure = error

    async def press(self, *buttons: Button | DPad) -> None:
        """Hold one or more buttons until released."""
        chord = _mask(buttons)
        async with self._lock:
            self._connected_client()
            self._buttons |= chord
            await self._send()

    async def release(self, *buttons: Button | DPad) -> None:
        """Release one or more held buttons."""
        chord = _mask(buttons)
        async with self._lock:
            self._connected_client()
            self._buttons &= ~chord
            await self._send()

    async def tap(self, *buttons: Button | DPad, duration: float = 0.12) -> None:
        """Hold a chord briefly while preserving other held buttons."""
        if not math.isfinite(duration) or duration <= 0:
            raise ValueError("Tap duration must be positive and finite")
        chord = _mask(buttons)
        token = object()
        async with self._lock:
            self._connected_client()
            self._taps[token] = chord
            await self._send()
        try:
            await asyncio.sleep(duration)
        finally:
            async with self._lock:
                if self._taps.pop(token, None) is not None:
                    await self._send()

    async def set_dpad(
        self, direction: DPad | Button = DPad.CENTER, *additional: Button
    ) -> None:
        """Replace the D-pad direction. Call without arguments to center it."""
        if isinstance(direction, DPad) and additional:
            raise ValueError("Pass one DPad direction, such as DPad.UP_RIGHT")
        # The original SDK accepted individual Button directions as positional arguments.
        directions = _mask((direction, *additional))
        if directions & ~_DPAD:
            raise ValueError("Expected a D-pad direction")
        if directions not in _VALID_DIRECTIONS:
            raise ValueError("D-pad directions cannot oppose one another")
        async with self._lock:
            self._connected_client()
            self._buttons = (self._buttons & ~_DPAD) | directions
            await self._send()

    async def set_left_stick(self, x: float, y: float) -> None:
        """Set and hold the left stick until changed. Use (0, 0) to center it.

        Each axis ranges from -1 to 1. Positive x is right and positive y is up.
        Other controls keep their positions. Use await asyncio.sleep(seconds)
        to hold for a duration, or send successive positions for a gradual move.
        """
        await self.set_sticks(left=(x, y))

    async def set_right_stick(self, x: float, y: float) -> None:
        """Set and hold the right stick until changed. Use (0, 0) to center it.

        Each axis ranges from -1 to 1. Positive x is right and positive y is up.
        Other controls keep their positions. Use await asyncio.sleep(seconds)
        to hold for a duration, or send successive positions for a gradual move.
        """
        await self.set_sticks(right=(x, y))

    async def set_sticks(
        self, *, left: tuple[float, float] | None = None, right: tuple[float, float] | None = None
    ) -> None:
        """Set and hold either or both sticks in one write. Omitted sticks stay put.

        Each (x, y) pair uses -1 to 1 per axis, right and up positive.
        Positions take effect immediately. Send intermediate positions for a sweep.
        Use (0, 0) to center a stick, or neutral() to clear every control.
        """
        left_axes = tuple(_axis(v) for v in left) if left is not None else None
        right_axes = tuple(_axis(v) for v in right) if right is not None else None
        if any(pair is not None and len(pair) != 2 for pair in (left_axes, right_axes)):
            raise ValueError("Each stick needs an (x, y) pair")
        async with self._lock:
            self._connected_client()
            self._axes = (left_axes or self._axes[:2]) + (right_axes or self._axes[2:])
            await self._send()

    async def neutral(self):
        """Release all buttons and center the D-pad and sticks."""
        async with self._lock:
            self._connected_client()
            self._reset_state()
            await self._send()

    async def usb_ready(self):
        """Check whether the USB host has enabled Pro Controller input reports."""
        async with self._lock:
            client = self._connected_client()
            status = await asyncio.wait_for(client.read_gatt_char(_STATUS_UUID), _WRITE_TIMEOUT)
            if len(status) != _STATE.size + 1 or status[0] != _VERSION:
                raise RuntimeError("Unexpected Liminal Switch firmware protocol")
            return bool(status[-1])


def __getattr__(name):
    if name == "SwitchProController":
        warnings.warn(
            "SwitchProController has been renamed to NintendoSwitchController",
            DeprecationWarning,
            stacklevel=2,
        )
        return NintendoSwitchController
    raise AttributeError(f"module {__name__!r} has no attribute {name!r}")


async def _main(args):
    async with NintendoSwitchController(address=args.address) as controller:
        if not await controller.usb_ready():
            raise SystemExit("Bluetooth is connected. The USB controller handshake is still pending.")
        print("Bluetooth connected and USB handshake complete.")
        if args.buttons:
            print(f"Sending {' + '.join(button.name for button in args.buttons)}")
            await controller.tap(*args.buttons, duration=args.duration)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("buttons", nargs="*", type=str.upper, choices=[button.name for button in Button],
                        metavar="BUTTON", help="buttons to tap together, such as A or L R")
    parser.add_argument("--address", help="specific BLE device address or macOS device UUID")
    parser.add_argument("--duration", type=float, default=0.12, help="tap duration in seconds")
    arguments = parser.parse_args()
    arguments.buttons = [Button[button] for button in arguments.buttons]
    try:
        asyncio.run(_main(arguments))
    except (BleakError, OSError, TimeoutError) as error:
        raise SystemExit(str(error)) from None
