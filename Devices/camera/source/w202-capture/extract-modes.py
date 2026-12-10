#!/usr/bin/env python3
"""Generate the diagnostic sensor tables from matching W202DS stock ELFs."""

import argparse
import hashlib
import struct
from pathlib import Path


SENSORS = (
    (
        "sc520cs_720p",
        "libsensor_sc520csp720p01192.so",
        "20b964a0f10dce68c69d5b8408ff507e0dbcc932ca37ae71e801cdc8b1d6698e",
        ((0x132E, 141),),
    ),
    (
        "gc13a0_full",
        "libsensor_gc13a0p720p01175.so",
        "8e90d61b6453607d4184576a63886035b4614b12beba73c32719bd5424ba5370",
        ((0x12C0, 395), (0x18EC, 101)),
    ),
    (
        "sc520cs_full",
        "libsensor_sc520csp720p01192.so",
        "20b964a0f10dce68c69d5b8408ff507e0dbcc932ca37ae71e801cdc8b1d6698e",
        ((0x1772, 125),),
    ),
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("stock", type=Path, help="Directory with both vendor libraries")
    parser.add_argument("output", type=Path, help="Path to w202_sensor_modes.h")
    args = parser.parse_args()
    lines = ["/* Generated locally by extract-modes.py. */"]
    for name, filename, digest, tables in SENSORS:
        elf = (args.stock / filename).read_bytes()
        if hashlib.sha256(elf).hexdigest() != digest:
            parser.error(f"{filename}: unknown binary; verify the mode table before use")
        lines.append(f"static const struct sensor_reg {name}[] = {{")
        # Both ELFs map .rodata with virtual addresses equal to file offsets.
        for offset, count in tables:
            for reg, val in struct.iter_unpack("<HH", elf[offset : offset + 4 * count]):
                if val > 0xFF or reg == 0xFFFF or (reg == 0x0100 and val):
                    parser.error(f"{filename}: unsupported I2C entry {reg:#06x}={val:#06x}")
                lines.append(f"\t{{ 0x{reg:04x}, 0x{val:02x} }},")
        lines.append("};\n")
    args.output.write_text("\n".join(lines), encoding="ascii")


if __name__ == "__main__":
    main()
