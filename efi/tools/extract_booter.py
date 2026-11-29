#!/usr/bin/env python3
import argparse
import hashlib
from pathlib import Path
import re
import struct
import zlib


IMAGE_SHA256 = "edacea964e7199268b031ac0baac60358eb6845b38456c0b3e7dc8e2c35daf86"
SIG_SHA256 = "52b5cb1af90737f9e41dbcd4f3d50f19b579e87b3b4e71fadecf54bbc2cf3929"
HEADER_WORDS = (0, 0x100, 0x8700, 0x6400, 1, 0x100, 0x8600, 0x100, 0)
IMAGE_SIZE = 0xEB00
MAX_DATA_SIZE = 1024 * 1024
PREFIX = "kgspBinArchiveBooterLoadUcode_GA100_BINDATA_LABEL_"
FUNCTION = re.compile(
    r'^// FUNCTION: kgspGetBinArchiveBooterLoadUcode_GA100\("BINDATA_LABEL_([A-Z_]+)"\)\s*$',
    re.MULTILINE,
)


class ExtractionError(ValueError):
    pass


def extract_blob(source, label):
    functions = list(FUNCTION.finditer(source))
    selected = [i for i, match in enumerate(functions) if match.group(1) == label]
    if len(selected) != 1:
        raise ExtractionError(f"{label}: missing or duplicate metadata")
    index = selected[0]
    end = functions[index + 1].start() if index + 1 < len(functions) else len(source)
    section = source[functions[index].end():end]
    name = PREFIX + label + "_data"
    declarations = re.findall(r'\b' + re.escape(name) + r'\s*\[', source)
    if len(declarations) != 1:
        raise ExtractionError(f"{label}: missing or duplicate array")
    array = re.search(
        r'static BINDATA_CONST NV_DECLARE_ALIGNED\(NvU64, 8\)\s+'
        + re.escape(name) + r'\s*\[\s*\]\s*=\s*\{([^}]*)\}\s*;',
        section,
    )
    if array is None:
        raise ExtractionError(f"{label}: invalid NvU64 array")
    metadata = section[:array.start()]

    def field(key):
        values = re.findall(r'^// ' + re.escape(key) + r': ([^\r\n]+)$', metadata, re.MULTILINE)
        if len(values) != 1:
            raise ExtractionError(f"{label}: missing or duplicate {key}")
        return values[0]

    def size(value):
        if not re.fullmatch(r'[1-9][0-9]*', value):
            raise ExtractionError(f"{label}: invalid size")
        result = int(value)
        if result > MAX_DATA_SIZE:
            raise ExtractionError(f"{label}: oversized metadata")
        return result

    compression = field("COMPRESSION")
    if compression not in ("YES", "NO") or field("COMPLEX_STRUCT") != "NO" or field("EXTERNAL") != "NO":
        raise ExtractionError(f"{label}: unsupported metadata")
    data_size = size(field("DATA SIZE (bytes)"))
    compressed_size = field("COMPRESSED SIZE (bytes)")
    if compression == "YES":
        stored_size = size(compressed_size)
    else:
        if compressed_size != "N/A":
            raise ExtractionError(f"{label}: unexpected compressed size")
        stored_size = data_size
    body = array.group(1)
    if not re.fullmatch(r'\s*(?:0x[0-9a-fA-F]{1,16}ULL\s*,\s*)+', body):
        raise ExtractionError(f"{label}: malformed NvU64 values")
    words = re.findall(r'0x([0-9a-fA-F]{1,16})ULL', body)
    if len(words) != (stored_size + 7) // 8:
        raise ExtractionError(f"{label}: array length does not match metadata")
    packed = b''.join(struct.pack('<Q', int(word, 16)) for word in words)
    if any(packed[stored_size:]):
        raise ExtractionError(f"{label}: nonzero word padding")
    stored = packed[:stored_size]
    if compression == "NO":
        return stored
    # NVIDIA omits the fixed ten-byte gzip header, but retains CRC and ISIZE.
    decoder = zlib.decompressobj(16 + zlib.MAX_WBITS)
    try:
        result = decoder.decompress(b'\x1f\x8b\x08\x00\x00\x00\x00\x00\x00\x03' + stored, data_size + 1)
    except zlib.error as error:
        raise ExtractionError(f"{label}: invalid gzip stream or CRC") from error
    if len(result) != data_size or not decoder.eof or decoder.unused_data or decoder.unconsumed_tail:
        raise ExtractionError(f"{label}: truncated, trailing, or incorrectly sized gzip stream")
    return result


def extract_image(source):
    blobs = {label: extract_blob(source, label) for label in
             ("IMAGE_PROD", "HEADER_PROD", "SIG_PROD", "PATCH_LOC", "PATCH_SIG")}
    image = blobs["IMAGE_PROD"]
    signature = blobs["SIG_PROD"]
    if len(image) != IMAGE_SIZE or hashlib.sha256(image).hexdigest() != IMAGE_SHA256:
        raise ExtractionError("production image fingerprint mismatch")
    if len(signature) != 384 or hashlib.sha256(signature).hexdigest() != SIG_SHA256:
        raise ExtractionError("production signature fingerprint mismatch")
    if blobs["HEADER_PROD"] != struct.pack('<9I', *HEADER_WORDS):
        raise ExtractionError("production header mismatch")
    if len(blobs["PATCH_LOC"]) != 4 or len(blobs["PATCH_SIG"]) != 4:
        raise ExtractionError("invalid patch metadata length")
    location, = struct.unpack('<I', blobs["PATCH_LOC"])
    offset, = struct.unpack('<I', blobs["PATCH_SIG"])
    if location + len(signature) > len(image) or offset != 0 or location != 0x8900:
        raise ExtractionError("invalid signature patch position")
    return image[:location] + signature + image[location + len(signature):]


def render_header(source):
    license_match = re.match(r'\s*(/\*.*?\*/)', source, re.DOTALL)
    if license_match is None or not all(text in license_match.group(1) for text in
            ("NVIDIA", "SPDX-License-Identifier: MIT", "Permission is hereby granted", "THE SOFTWARE IS PROVIDED")):
        raise ExtractionError("missing NVIDIA copyright/license")
    image = extract_image(source)
    rows = ['    ' + ', '.join(f'0x{byte:02x}' for byte in image[i:i + 12]) + ','
            for i in range(0, len(image), 12)]
    return '\n'.join([
        license_match.group(1), '', '#ifndef CMP_BOOTER_IMAGE_H', '#define CMP_BOOTER_IMAGE_H',
        '', '#include <stdint.h>', '', '#define CMP_BOOTER_NS_SIZE 0x100',
        '#define CMP_BOOTER_DATA_OFFSET 0x8700', '#define CMP_BOOTER_DATA_SIZE 0x6400',
        f'#define CMP_BOOTER_IMAGE_SHA256 "{hashlib.sha256(image).hexdigest()}"',
        '', 'const uint8_t cmp_booter_image[0xeb00] = {', *rows, '};', '', '#endif', '',
    ])


def main(argv=None):
    parser = argparse.ArgumentParser(description="Extract and authenticate the embedded GA100 production booter")
    parser.add_argument('source', type=Path, help="NVIDIA generated GA100 booter C source")
    parser.add_argument('output', type=Path, help="generated header (normally build/booter_image.h)")
    args = parser.parse_args(argv)
    try:
        header = render_header(args.source.read_text(encoding='utf-8'))
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(header, encoding='utf-8')
    except (OSError, UnicodeError, ExtractionError) as error:
        parser.exit(1, f"extract_booter: {error}\n")
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
