"""
Firmware package: image + asset pack + trailer, as built by
cmake/pack_fw_assets.py (see there for the layout).
"""

import struct
import zlib

TRAILER = struct.Struct("<4sIII")  # magic, image size, pack size, CRC-32
PACK_HEADER = struct.Struct("<4sHHII16s")  # magic, version, header size, payload size, CRC-32, build id
IMAGE_MAX = 0x1D800  # 118 KiB application area
ZONE_SIZE = 0x4000  # 16 KiB asset zone per firmware slot


def split(data: bytes) -> tuple[bytes, bytes | None]:
    """Return (image, asset pack). The pack is None for a plain firmware image."""

    data = bytes(data)
    if len(data) < TRAILER.size or data[-TRAILER.size :][:4] != b"FWAT":
        if len(data) > IMAGE_MAX:
            raise ValueError(
                "image is {} bytes, the radio holds {}".format(len(data), IMAGE_MAX)
            )
        return data, None

    body = data[: -TRAILER.size]
    _, image_size, pack_size, crc = TRAILER.unpack(data[-TRAILER.size :])
    if not 0 < image_size <= IMAGE_MAX or image_size + pack_size != len(body):
        raise ValueError("bad package layout")
    if zlib.crc32(body) != crc:
        raise ValueError("package CRC mismatch")

    image, pack = body[:image_size], body[image_size:]
    build_id(pack)
    return image, pack


def build_id(pack: bytes) -> bytes:
    """Check an asset pack and return the build id of its firmware."""

    if not PACK_HEADER.size < len(pack) <= ZONE_SIZE:
        raise ValueError("bad asset pack size")
    magic, version, header_size, size, crc, bid = PACK_HEADER.unpack_from(pack)
    payload = pack[PACK_HEADER.size :]
    if (magic, version, header_size) != (b"FWA1", 1, PACK_HEADER.size):
        raise ValueError("unsupported asset pack")
    if size != len(payload) or zlib.crc32(payload) != crc:
        raise ValueError("damaged asset pack")
    return bid
