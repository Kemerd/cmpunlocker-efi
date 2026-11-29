import gzip
import hashlib
import importlib.util
from pathlib import Path
import struct
import tempfile
import unittest
from unittest import mock


SPEC = importlib.util.spec_from_file_location(
    'extract_booter', Path(__file__).resolve().parents[1] / 'tools' / 'extract_booter.py')
booter = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(booter)


def blob(label='IMAGE_PROD', data=b'abcdefghijk', compressed=False, stored=None, size=None):
    if stored is None:
        stored = gzip.compress(data, mtime=0)[10:] if compressed else data
    packed = stored + bytes((-len(stored)) % 8)
    words = ', '.join(f'0x{word:016x}ULL' for word in struct.unpack('<' + 'Q' * (len(packed) // 8), packed))
    return (
        f'// FUNCTION: kgspGetBinArchiveBooterLoadUcode_GA100("BINDATA_LABEL_{label}")\n'
        f'// COMPRESSION: {"YES" if compressed else "NO"}\n'
        '// COMPLEX_STRUCT: NO\n'
        f'// DATA SIZE (bytes): {len(data) if size is None else size}\n'
        f'// COMPRESSED SIZE (bytes): {len(stored) if compressed else "N/A"}\n'
        '// EXTERNAL: NO\n'
        f'static BINDATA_CONST NV_DECLARE_ALIGNED(NvU64, 8) {booter.PREFIX}{label}_data[] =\n'
        '{\n' + words + ',\n};\n'
    )


class ExtractBlobTest(unittest.TestCase):
    def extract(self, text):
        return booter.extract_blob(text, 'IMAGE_PROD')

    def rejected(self, text):
        with self.assertRaises(booter.ExtractionError):
            self.extract(text)

    def test_uncompressed_little_endian_and_padding(self):
        self.assertEqual(self.extract(blob()), b'abcdefghijk')

    def test_compressed(self):
        data = bytes(range(256)) * 8
        self.assertEqual(self.extract(blob(data=data, compressed=True)), data)

    def test_short_array(self):
        self.rejected(blob(stored=b'abcdefgh', size=11))

    def test_oversized_array(self):
        self.rejected(blob(stored=bytes(24), size=11))

    def test_oversized_metadata(self):
        self.rejected(blob(size=booter.MAX_DATA_SIZE + 1))

    def test_nonzero_padding(self):
        self.rejected(blob(stored=b'abcdefghijkXXXXX', size=11))

    def test_truncated_gzip(self):
        data = b'abc' * 100
        self.rejected(blob(data=data, compressed=True, stored=gzip.compress(data, mtime=0)[10:-2]))

    def test_crc_failure(self):
        data = b'abc' * 100
        stored = bytearray(gzip.compress(data, mtime=0)[10:])
        stored[-8] ^= 1
        self.rejected(blob(data=data, compressed=True, stored=bytes(stored)))

    def test_isize_failure(self):
        data = b'abc' * 100
        stored = bytearray(gzip.compress(data, mtime=0)[10:])
        stored[-4] ^= 1
        self.rejected(blob(data=data, compressed=True, stored=bytes(stored)))

    def test_decompressed_size_mismatch(self):
        for size in (10, 12):
            with self.subTest(size=size):
                self.rejected(blob(compressed=True, size=size))

    def test_trailing_gzip_data(self):
        data = b'abc' * 100
        stored = gzip.compress(data, mtime=0)[10:] + b'x'
        self.rejected(blob(data=data, compressed=True, stored=stored))

    def test_missing_and_duplicate_records(self):
        self.rejected('')
        self.rejected(blob() + blob())

    def test_duplicate_array(self):
        text = blob()
        self.rejected(text + text[text.index('static '):])

    def test_missing_and_duplicate_metadata(self):
        text = blob()
        self.rejected(text.replace('// COMPRESSION: NO\n', ''))
        self.rejected(text.replace('// COMPRESSION: NO\n', '// COMPRESSION: NO\n' * 2))

    def test_malformed_metadata(self):
        for old, new in (('COMPRESSION: NO', 'COMPRESSION: MAYBE'),
                         ('DATA SIZE (bytes): 11', 'DATA SIZE (bytes): -1'),
                         ('DATA SIZE (bytes): 11', 'DATA SIZE (bytes): 0'),
                         ('COMPRESSED SIZE (bytes): N/A', 'COMPRESSED SIZE (bytes): 11'),
                         ('EXTERNAL: NO', 'EXTERNAL: YES'),
                         ('COMPLEX_STRUCT: NO', 'COMPLEX_STRUCT: YES')):
            with self.subTest(new=new):
                self.rejected(blob().replace(old, new))

    def test_malformed_words(self):
        for replacement in ('0x10000000000000000ULL', '1', 'evil()', '0xGGULL'):
            with self.subTest(replacement=replacement):
                self.rejected(blob().replace('0x6867666564636261ULL', replacement))


class ExtractImageTest(unittest.TestCase):
    def setUp(self):
        self.image = bytes(booter.IMAGE_SIZE)
        self.signature = bytes(range(128)) * 3
        self.parts = {
            'IMAGE_PROD': self.image,
            'HEADER_PROD': struct.pack('<9I', *booter.HEADER_WORDS),
            'SIG_PROD': self.signature,
            'PATCH_LOC': struct.pack('<I', 0x8900),
            'PATCH_SIG': struct.pack('<I', 0),
        }

    def source(self):
        return ''.join(blob(label, data) for label, data in self.parts.items())

    def fingerprints(self):
        return mock.patch.multiple(booter, IMAGE_SHA256=hashlib.sha256(self.image).hexdigest(),
                                   SIG_SHA256=hashlib.sha256(self.signature).hexdigest())

    def test_real_fingerprint_rejects_synthetic_image(self):
        with self.assertRaisesRegex(booter.ExtractionError, 'image fingerprint'):
            booter.extract_image(self.source())

    def test_signature_fingerprint_failure(self):
        with mock.patch.object(booter, 'IMAGE_SHA256', hashlib.sha256(self.image).hexdigest()):
            with self.assertRaisesRegex(booter.ExtractionError, 'signature fingerprint'):
                booter.extract_image(self.source())

    def test_patch_after_validation(self):
        with self.fingerprints():
            result = booter.extract_image(self.source())
        self.assertEqual(len(result), booter.IMAGE_SIZE)
        self.assertEqual(result[:0x8900], self.image[:0x8900])
        self.assertEqual(result[0x8900:0x8A80], self.signature)
        self.assertEqual(result[0x8A80:], self.image[0x8A80:])

    def test_header_and_patch_validation(self):
        for label, data in (
            ('HEADER_PROD', bytes(36)), ('PATCH_LOC', b'x'),
            ('PATCH_SIG', b'x'), ('PATCH_LOC', struct.pack('<I', booter.IMAGE_SIZE - 1)),
            ('PATCH_LOC', struct.pack('<I', 0x8800)), ('PATCH_SIG', struct.pack('<I', 1)),
        ):
            with self.subTest(label=label, data=data), self.fingerprints():
                with mock.patch.dict(self.parts, {label: data}):
                    with self.assertRaises(booter.ExtractionError):
                        booter.extract_image(self.source())

    def test_render_license_and_digest(self):
        license_text = ('/* NVIDIA\nSPDX-License-Identifier: MIT\n'
                        'Permission is hereby granted\nTHE SOFTWARE IS PROVIDED\n*/')
        with self.fingerprints():
            source = license_text + '\n' + self.source()
            header = booter.render_header(source)
            image = booter.extract_image(source)
        self.assertTrue(header.startswith(license_text))
        self.assertIn('const uint8_t cmp_booter_image[0xeb00]', header)
        self.assertIn('#define CMP_BOOTER_NS_SIZE 0x100', header)
        self.assertIn('#define CMP_BOOTER_DATA_OFFSET 0x8700', header)
        self.assertIn('#define CMP_BOOTER_DATA_SIZE 0x6400', header)
        self.assertIn(hashlib.sha256(image).hexdigest(), header)

    def test_missing_license(self):
        with self.assertRaisesRegex(booter.ExtractionError, 'license'):
            booter.render_header(self.source())

    def test_cli_writes_requested_output(self):
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / 'source.c'
            output = Path(directory) / 'build' / 'booter_image.h'
            source.write_text('source', encoding='utf-8')
            with mock.patch.object(booter, 'render_header', return_value='header\n') as render:
                self.assertEqual(booter.main([str(source), str(output)]), 0)
            render.assert_called_once_with('source')
            self.assertEqual(output.read_text(encoding='utf-8'), 'header\n')

    def test_cli_validation_failure_preserves_output(self):
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / 'source.c'
            output = Path(directory) / 'booter_image.h'
            source.write_text('invalid', encoding='utf-8')
            output.write_text('existing', encoding='utf-8')
            with mock.patch('sys.stderr'), self.assertRaises(SystemExit) as raised:
                booter.main([str(source), str(output)])
            self.assertEqual(raised.exception.code, 1)
            self.assertEqual(output.read_text(encoding='utf-8'), 'existing')


if __name__ == '__main__':
    unittest.main()
