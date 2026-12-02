"""ORWV, Outer Shell's offset archive format, for tests and tools written in Python.

See Backend/OffsetArchive.inc for the format.
"""
import struct

OFFSET_ARCHIVE_MAGIC = b"ORWV"
OFFSET_ARCHIVE_VERSION = 1
OFFSET_ARCHIVE_HEADER = struct.Struct("<4sIQ")
OFFSET_ARCHIVE_NODE = struct.Struct("<B7xQQ")


def offset_archive_encode(value):
    output = bytearray(OFFSET_ARCHIVE_HEADER.pack(
        OFFSET_ARCHIVE_MAGIC,
        OFFSET_ARCHIVE_VERSION,
        0,
    ))

    def append_node(node_type, payload, count=0):
        offset = len(output)
        output.extend(OFFSET_ARCHIVE_NODE.pack(node_type, payload, count))
        return offset

    def append_value(item):
        if isinstance(item, dict):
            entries = []
            for key in sorted(item, key=lambda name: str(name).encode("utf-8")):
                if item[key] is None:
                    continue
                entries.append((append_value(str(key)), append_value(item[key])))
            payload = len(output)
            for key_offset, value_offset in entries:
                output.extend(struct.pack("<QQ", key_offset, value_offset))
            return append_node(8, payload, len(entries))
        if isinstance(item, (list, tuple)):
            offsets = [append_value(value) for value in item if value is not None]
            payload = len(output)
            for offset in offsets:
                output.extend(struct.pack("<Q", offset))
            return append_node(7, payload, len(offsets))
        if isinstance(item, str):
            encoded = item.encode("utf-8")
            payload = len(output)
            output.extend(encoded)
            return append_node(5, payload, len(encoded))
        if isinstance(item, bytes):
            payload = len(output)
            output.extend(item)
            return append_node(6, payload, len(item))
        if isinstance(item, bool):
            return append_node(2, 1 if item else 0)
        if isinstance(item, int):
            return append_node(3, item & 0xffffffffffffffff)
        if isinstance(item, float):
            return append_node(4, struct.unpack("<Q", struct.pack("<d", item))[0])
        raise ValueError("The binary catalog contains an unsupported value.")

    root = append_value(value)
    struct.pack_into("<Q", output, 8, root)
    return bytes(output)


def offset_archive_decode(data):
    if len(data) < OFFSET_ARCHIVE_HEADER.size:
        raise ValueError("The binary catalog resource is invalid.")
    magic, version, root = OFFSET_ARCHIVE_HEADER.unpack_from(data)
    if magic != OFFSET_ARCHIVE_MAGIC or version != OFFSET_ARCHIVE_VERSION:
        raise ValueError("The binary catalog resource is invalid.")

    def checked_range(offset, length):
        if offset < 0 or length < 0 or offset > len(data) - length:
            raise ValueError("The binary catalog resource is invalid.")
        return data[offset:offset + length]

    def decode_value(offset, depth=0):
        if depth >= 128 or offset < OFFSET_ARCHIVE_HEADER.size:
            raise ValueError("The binary catalog resource is invalid.")
        checked_range(offset, OFFSET_ARCHIVE_NODE.size)
        node_type, payload, count = OFFSET_ARCHIVE_NODE.unpack_from(data, offset)
        if node_type == 2:
            if payload > 1:
                raise ValueError("The binary catalog resource is invalid.")
            return payload == 1
        if node_type == 3:
            return struct.unpack("<q", struct.pack("<Q", payload))[0]
        if node_type == 4:
            return struct.unpack("<d", struct.pack("<Q", payload))[0]
        if node_type == 5:
            return checked_range(payload, count).decode("utf-8")
        if node_type == 6:
            return bytes(checked_range(payload, count))
        if node_type == 7:
            checked_range(payload, count * 8)
            return [
                decode_value(struct.unpack_from("<Q", data, payload + index * 8)[0], depth + 1)
                for index in range(count)
            ]
        if node_type == 8:
            checked_range(payload, count * 16)
            value = {}
            for index in range(count):
                entry = payload + index * 16
                key_offset, value_offset = struct.unpack_from("<QQ", data, entry)
                key = decode_value(key_offset, depth + 1)
                if not isinstance(key, str) or key in value:
                    raise ValueError("The binary catalog resource is invalid.")
                value[key] = decode_value(value_offset, depth + 1)
            return value
        if node_type == 9:
            return struct.unpack("<d", struct.pack("<Q", payload))[0]
        raise ValueError("The binary catalog resource is invalid.")

    return decode_value(root)
