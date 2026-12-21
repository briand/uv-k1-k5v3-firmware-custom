"""
Write the firmware assets (fonts, menu texts) through the running firmware.

They live in the external SPI flash, which the stock bootloader can't write, so
this happens once the radio has restarted on the firmware just flashed. Commands
0x0750..0x0757, see App/app/uart.c.
"""

import struct
from time import monotonic, sleep, time

from serial import Serial, SerialException

import _package as pk
import _ports
import msg as mm

_RUNNING_SLOT = 0xFF  # the firmware resolves it to its own slot
_CHUNK = 128
_BOOT_TIMEOUT_S = 60  # the first boot also backs up the new firmware


class AssetError(Exception):
    pass


class _Timeout(AssetError):
    pass


class _Link:

    def __init__(self, port: str):
        self.ser = Serial(port, baudrate=38400, timeout=0.02, write_timeout=2)
        self.timestamp = 0xFFFFFFFF & int(time())

    def close(self):
        try:
            self.ser.close()
        except (SerialException, OSError):
            pass

    def command(self, msg_type: int, data: bytes, timeout: float) -> bytes:
        """Send a command and return the data of its reply (type + 1)"""

        msg = mm.Msg.make(msg_type, len(data))
        msg.buf[4:] = data
        self.ser.reset_input_buffer()
        self.ser.write(mm.make_packet(msg.buf))

        rx = bytearray()
        deadline = monotonic() + timeout
        while monotonic() < deadline:
            rx += self.ser.read(self.ser.in_waiting or 1)
            while True:
                before = len(rx)
                reply = mm.fetch(rx)
                if reply and reply.get_msg_type() == msg_type + 1:
                    return bytes(reply.buf[4:])
                if not reply and len(rx) == before:
                    break
        raise _Timeout("no reply to command {:04x}".format(msg_type))

    def running_build_id(self) -> bytes:
        # Writes are only accepted with the timestamp of this handshake
        self.command(0x0514, struct.pack("<I", self.timestamp), 1)
        reply = self.command(0x0750, bytes([_RUNNING_SLOT]), 3)
        # slot, status, running slot, loaded, pack header, build id
        return reply[4 + pk.PACK_HEADER.size :][:16]

    def erase(self):
        self._check(
            self.command(
                0x0752, struct.pack("<BxI", _RUNNING_SLOT, self.timestamp), 30
            ),
            "erase",
        )

    def write(self, off: int, chunk: bytes):
        data = struct.pack("<BxIHI", _RUNNING_SLOT, off, len(chunk), self.timestamp)
        for attempt in range(5):
            try:
                # Safe to repeat: it programs the same bytes again
                reply = self.command(0x0754, data + chunk, 1.5)
                break
            except _Timeout:
                if attempt == 4:
                    raise
        self._check(reply, "write at {}".format(off))

    def validate(self):
        self._check(self.command(0x0756, bytes([_RUNNING_SLOT]), 5), "verify")

    def _check(self, reply: bytes, what: str):
        if reply[1] != 0:
            raise AssetError("{} failed: status {}".format(what, reply[1]))


def _wait_for_firmware(flash_port: str, build_id: bytes) -> _Link:
    """Wait until a port answers as the firmware with this build id"""

    # A programming cable keeps its port across the restart. Over USB-C the
    # firmware shows up as another device.
    cable = not _ports.is_radio_usb(flash_port)
    other_build = None

    deadline = monotonic() + _BOOT_TIMEOUT_S
    while monotonic() < deadline:
        for port in [flash_port] if cable else _ports.find(_ports.PID_FIRMWARE):
            link = None
            try:
                link = _Link(port)
                running = link.running_build_id()
                if running == build_id:
                    print("Radio is running the new firmware on {}".format(port))
                    return link
                other_build = port
            except (_Timeout, SerialException, OSError):
                pass  # still booting, or not fully enumerated
            if link:
                link.close()
        sleep(0.3)

    if other_build:
        raise AssetError("{} is running a different build".format(other_build))
    raise AssetError("the radio did not come back")


def write_assets(flash_port: str, pack: bytes):

    print("Waiting for the radio to restart..")
    link = _wait_for_firmware(flash_port, pk.build_id(pack))
    try:
        print("Writing assets, {} bytes..".format(len(pack)))
        link.erase()
        # Header last, so that an interrupted write never validates
        header = pk.PACK_HEADER.size
        for off in range(header, len(pack), _CHUNK):
            link.write(off, pack[off : off + _CHUNK])
        link.write(0, pack[:header])
        link.validate()
    except (SerialException, OSError) as e:
        raise AssetError("serial port lost: {}".format(e))
    finally:
        link.close()
    print("Assets written and verified")
