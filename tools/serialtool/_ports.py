"""
Find the radio's USB-C serial port
"""

from serial.tools import list_ports

USB_VID = 0x36B7
PID_BOOTLOADER = 0x0001  # "K1 CPS"
PID_FIRMWARE = 0xFFFF  # App/usb/usbd_cdc_if.c


def find(pid: int) -> list[str]:
    return [p.device for p in list_ports.comports() if (p.vid, p.pid) == (USB_VID, pid)]


def is_radio_usb(port: str) -> bool:
    return any(p.device == port and p.vid == USB_VID for p in list_ports.comports())


def can_identify() -> bool:
    # pyserial 3.4 reports no USB IDs at all on recent macOS
    return any(p.vid is not None for p in list_ports.comports())
