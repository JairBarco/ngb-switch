import os
import struct
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from ngbtool import xbe  # noqa: E402
from tests import synthetic_xbe as syn  # noqa: E402


class ParseSynthetic(unittest.TestCase):
    def setUp(self):
        self.data = syn.build()
        self.x = xbe.parse(self.data)

    def test_header(self):
        self.assertEqual(self.x.base_address, syn.BASE)
        self.assertEqual(self.x.entry_point, syn.TEXT_VA)
        self.assertFalse(self.x.is_debug)
        self.assertEqual(self.x.kernel_thunk_addr, syn.RDATA_VA)

    def test_certificate(self):
        c = self.x.certificate
        self.assertEqual(c.title_id_hex, "4E470001")
        self.assertEqual(c.title_name, "SYNTHETIC TEST")
        self.assertEqual(c.regions, ["NA"])
        self.assertEqual(c.version, 1)

    def test_sections(self):
        names = [s.name for s in self.x.sections]
        self.assertEqual(names, [".text", ".rdata"])
        text = self.x.sections[0]
        self.assertTrue(text.executable)
        self.assertFalse(self.x.sections[1].executable)
        self.assertEqual(self.data[text.raw_addr:text.raw_addr + text.raw_size], syn.TEXT_BYTES)
        self.assertIs(self.x.section_at(syn.TEXT_VA + 2), text)
        self.assertIsNone(self.x.section_at(0x00500000))

    def test_libraries_kernel_tls(self):
        self.assertEqual(len(self.x.libraries), 1)
        lib = self.x.libraries[0]
        self.assertEqual((lib.name, lib.major, lib.minor, lib.build), ("XAPILIB", 1, 0, 5849))
        self.assertEqual(self.x.kernel_imports, [1, 49, 187])
        self.assertIsNotNone(self.x.tls)
        self.assertEqual(self.x.tls.raw_data_start, syn.RDATA_VA + 0x40)

    def test_va_to_file_offset(self):
        self.assertEqual(xbe.va_to_file_offset(self.x, syn.TEXT_VA), syn.TEXT_RAW)
        self.assertEqual(xbe.va_to_file_offset(self.x, syn.BASE + 0x104), 0x104)
        with self.assertRaises(xbe.XbeError):
            xbe.va_to_file_offset(self.x, 0x00500000)

    def test_summary_has_no_bytes(self):
        s = xbe.summary(self.x)
        self.assertEqual(s["entry_point"], "0x00011000")
        self.assertEqual(s["certificate"]["title_id"], "4E470001")
        self.assertNotIn("data", s)


class Variants(unittest.TestCase):
    def test_debug_keys(self):
        x = xbe.parse(syn.build(debug=True))
        self.assertTrue(x.is_debug)
        self.assertEqual(x.entry_point, syn.TEXT_VA)
        self.assertEqual(x.kernel_thunk_addr, syn.RDATA_VA)

    def test_regions_and_no_tls(self):
        x = xbe.parse(syn.build(region=0x7, tls=False, ordinals=()))
        self.assertEqual(x.certificate.regions, ["NA", "JP", "ROW"])
        self.assertIsNone(x.tls)
        self.assertEqual(x.kernel_imports, [])

    def test_sections_hash_ignores_header_only(self):
        a, b = syn.build(), syn.build(header_padding=b"\x01\x02\x03\x04")
        self.assertNotEqual(a, b)
        ha = xbe.sections_sha256(xbe.parse(a), a)
        self.assertEqual(ha, xbe.sections_sha256(xbe.parse(b), b))
        c = syn.build(text=bytes([0x31, 0xC0, 0xC3]))  # xor eax,eax; ret
        self.assertNotEqual(ha, xbe.sections_sha256(xbe.parse(c), c))


class Malformed(unittest.TestCase):
    def test_empty_and_short(self):
        for data in (b"", b"XBEH", syn.build()[:0x100]):
            with self.assertRaises(xbe.XbeError):
                xbe.parse(data)

    def test_bad_magic(self):
        data = bytearray(syn.build())
        data[0:4] = b"MZ\x90\x00"
        with self.assertRaises(xbe.XbeError):
            xbe.parse(bytes(data))

    def test_truncated_sections(self):
        data = syn.build()
        with self.assertRaises(xbe.XbeError):
            xbe.parse(data[:syn.RDATA_RAW + 8])

    def test_section_count_out_of_range(self):
        data = bytearray(syn.build())
        struct.pack_into("<I", data, 0x11C, 0)
        with self.assertRaises(xbe.XbeError):
            xbe.parse(bytes(data))
        struct.pack_into("<I", data, 0x11C, 100000)
        with self.assertRaises(xbe.XbeError):
            xbe.parse(bytes(data))

    def test_cert_pointer_outside_headers(self):
        data = bytearray(syn.build())
        struct.pack_into("<I", data, 0x118, 0x7FFF0000)
        with self.assertRaises(xbe.XbeError):
            xbe.parse(bytes(data))

    def test_thunk_entry_without_ordinal_flag(self):
        data = bytearray(syn.build())
        struct.pack_into("<I", data, syn.RDATA_RAW, 0x00000005)
        with self.assertRaises(xbe.XbeError):
            xbe.parse(bytes(data))

    def test_every_truncation_fails_cleanly(self):
        data = syn.build()
        for n in range(0, len(data), 7):
            try:
                xbe.parse(data[:n])
            except xbe.XbeError:
                pass  # expected; any other exception type fails the test


if __name__ == "__main__":
    unittest.main()
