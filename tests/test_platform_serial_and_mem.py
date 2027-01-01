#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host tests for XNU plain-string platform serial publication, ADT serial injection,
and 16 GiB full-memory ADT table wiring in esp_export.py."""

import json
import struct
import subprocess
import sys
import tempfile
import types
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(ROOT / "tools/_lib"))

import device_package as package  # noqa: E402
import esp_export  # noqa: E402


def _adt_node(name, properties=(), children=()):
    items = [("name", name.encode() + b"\0"), *properties]
    raw = struct.pack("<II", len(items), len(children))
    for key, value in items:
        raw += struct.pack("<32sI", key.encode(), len(value)) + value + bytes(-len(value) % 4)
    return raw + b"".join(children)


def _sample_adt(*, panel=False, extra=()):
    chosen = _adt_node(
        "chosen",
        [
            ("darwinboot-memory-size", struct.pack("<Q", 0x2E0000000)),
            ("unique-chip-id", struct.pack("<Q", 0x123456789ABCDEF0)),
        ],
        [_adt_node("memory-map", [("GpuAddon", bytes(16))])],
    )
    if panel:
        product = _adt_node("product", [
            ("artwork-device-subtype", struct.pack("<I", 1986)),
            ("fdr-product-type", b"Mac17,11\0"),
            ("partially-occluded-display", struct.pack("<I", 1)),
        ])
        return _adt_node("device-tree", [
            ("compatible", b"K114cAP\0huawei,gaokun3\0qcom,sc8280xp\0"),
            ("model", b"Mac17,11\0"), *extra,
        ], [chosen, _adt_node("cpus"), product])
    return _adt_node("device-tree", [("compatible", b"K114cAP\0")], [chosen, _adt_node("cpus")])


class TestPlatformSerialAndFullMem(unittest.TestCase):
    def test_platform_serial_patch_asan(self):
        patch_path = ROOT / "board/gaokun3/patches/xnu/platform-serial-string.patch"
        patch = patch_path.read_text()
        self.assertIn("OSDynamicCast(OSData, getProvider()->getProperty(\"serial-number\"))", patch)
        self.assertIn("OSString::withCString(sbuf)", patch)
        # Extract the added fallback block from the patch and test it under ASan/UBSan.
        added = "\n".join(
            line[1:]
            for line in patch.splitlines()
            if line.startswith("+") and not line.startswith("+++")
        )
        fallback = added[added.index("if (serNoString == NULL"):]
        harness = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

struct OSData {
    const unsigned char *buf;
    unsigned int len;
    unsigned int getLength() const { return len; }
    const void *getBytesNoCopy() const { return buf; }
};
struct OSString {
    char s[64];
    static OSString *withCString(const char *c) {
        OSString *o = (OSString *)calloc(1, sizeof(OSString));
        strncpy(o->s, c, sizeof(o->s) - 1);
        return o;
    }
    void release() { free(this); }
};

static OSString *parse_serial(const unsigned char *bytes, unsigned int len) {
    OSData data{bytes, len};
    OSData *mydata = &data;
    OSString *serNoString = nullptr;
@FALLBACK@
    return serNoString;
}

int main() {
    // 1. Standard NUL-terminated 12-char serial.
    const unsigned char s1[] = "C02GK3AB1234";
    OSString *r1 = parse_serial(s1, sizeof(s1));
    assert(r1 != nullptr && strcmp(r1->s, "C02GK3AB1234") == 0);
    r1->release();

    // 2. Non-NUL-terminated ASCII bytes.
    const unsigned char s2[10] = {'G','K','3','0','1','2','3','4','5','6'};
    OSString *r2 = parse_serial(s2, sizeof(s2));
    assert(r2 != nullptr && strcmp(r2->s, "GK30123456") == 0);
    r2->release();

    // 3. Empty or leading-NUL data returns NULL.
    const unsigned char s3[] = "";
    assert(parse_serial(s3, 0) == nullptr);
    assert(parse_serial(s3, 1) == nullptr);

    // 4. Control / non-printable byte rejected cleanly.
    const unsigned char s4[] = {'A', 'B', 0x07, 'C', '\0'};
    assert(parse_serial(s4, sizeof(s4)) == nullptr);
    const unsigned char s5[] = {'A', 'B', 0x80, 'C', '\0'};
    assert(parse_serial(s5, sizeof(s5)) == nullptr);

    // 5. Overlong (>63 B) string safely bounded to 63 chars without buffer overflow.
    unsigned char s6[80];
    memset(s6, 'Z', sizeof(s6));
    OSString *r6 = parse_serial(s6, sizeof(s6));
    assert(r6 != nullptr && strlen(r6->s) == 63);
    r6->release();
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "serial_test"
            subprocess.run(
                [
                    "clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    "-x", "c++", "-", "-o", exe,
                ],
                text=True,
                check=True,
                input=harness.replace("@FALLBACK@", fallback),
            )
            subprocess.run([exe], check=True)

    def test_adt_set_serial(self):
        base = _sample_adt()
        out = package.adt_set_serial(base, "GK3TEST12345", mlb="GK3MLB00000012345")
        parsed = package.props(out)
        self.assertEqual(parsed["/device-tree"]["serial-number"], b"GK3TEST12345\0")
        self.assertEqual(parsed["/device-tree"]["mlb-serial-number"], b"GK3MLB00000012345\0")
        self.assertEqual(parsed["/device-tree"]["compatible"], b"K114cAP\0")
        # Idempotent re-application and clean overwrite.
        self.assertEqual(package.adt_set_serial(out, "GK3TEST12345", mlb="GK3MLB00000012345"), out)
        updated = package.adt_set_serial(out, "GK3NEXT98765")
        self.assertEqual(package.props(updated)["/device-tree"]["serial-number"], b"GK3NEXT98765\0")
        self.assertEqual(package.props(updated)["/device-tree"]["mlb-serial-number"], b"GK3MLB00000012345\0")
        # Invalid inputs rejected.
        for bad in ("short", "bad-dash!", "bad space 123", "A" * 21):
            with self.assertRaises(ValueError):
                package.adt_set_serial(base, bad)

    def test_flat_panel_preserves_every_other_property(self):
        source = _sample_adt(panel=True)
        result = package.flat_panel_adt(source)
        expected = package.props(source)
        expected["/device-tree/product"]["artwork-device-subtype"] = struct.pack("<I", 1600)
        self.assertEqual(package.props(result), expected)
        self.assertEqual(len(source), len(result))
        self.assertEqual(package.flat_panel_adt(result), result)

    def test_flat_panel_rejects_other_boards_and_ambiguous_input(self):
        source = _sample_adt(panel=True)
        record = struct.pack("<32sII", b"artwork-device-subtype", 4, 1986)
        for bad in (_sample_adt(), source.replace(b"gaokun3", b"gaokun4"),
                    source.replace(b"Mac17,11", b"Mac17,12"),
                    source.replace(record, record[:-4] + bytes(4)),
                    source.replace(b"artwork-device-subtype", b"xrtwork-device-subtype"),
                    _sample_adt(panel=True, extra=[("other", record)])):
            with self.subTest(length=len(bad)), self.assertRaises(ValueError):
                package.flat_panel_adt(bad)

    def test_esp_export_internal_fullmem_and_serial(self):
        self._export_panel([], 1600)
        self._export_panel(["--flat-panel"], 1600)
        self._export_panel(["--no-flat-panel"], 1986)

    def test_esp_export_saved_beta_keeps_artwork(self):
        self._export_panel([], 1986, build="26C5035r")

    def test_esp_export_wrong_panel_leaves_no_output(self):
        self._export_panel([], None)

    def _export_panel(self, options, expected, *, build="26C62"):
        with tempfile.TemporaryDirectory() as td:
            base = Path(td)
            folder = base / "cand"
            folder.mkdir()
            (folder / "device.json").write_text(json.dumps({"build": build}))
            root = base / "package"
            root.mkdir()
            loader = base / "BOOTAA64.EFI"
            loader.write_bytes(b"internal-loader")
            darwinboot = base / "DarwinBoot.efi"
            darwinboot.write_bytes(b"hdr\0darwinboot-memory-excluded\0darwinboot-memory-outside\0")
            slbounce = base / "Gaokun3SlBounce.efi"
            slbounce.write_bytes(b"slbounce")
            tcb = base / "tcblaunch.exe"
            tcb.write_bytes(b"tcb")

            menu = (
                '[[driver]]\npath = "Drivers/Gaokun3SlBounce.efi"\n'
                '[[driver]]\npath = "Drivers/DarwinBoot.efi"\n'
                '[[entry]]\ntitle = "Gaokun - D39"\npath = "Payloads/kernel-d31.macho"\n'
                'args = "-v keepsyms=1"\n'
            ).encode()
            (root / "unixnu.toml").write_bytes(menu)
            (root / "kernel-d31.macho").write_bytes(
                b"K\0darwinboot-memory-excluded\0darwinboot-memory-outside-kept\0"
            )
            source = _sample_adt(panel=True)
            if expected is None:
                source = source.replace(b"Mac17,11", b"Mac17,12")
            (root / "kernel-d31.macho.adt").write_bytes(source)

            pkg = mock.Mock(
                OUT=base,
                MENU="unixnu.toml",
                D31="kernel-d31.macho",
                U=ROOT / ".build/src/UniXNU",
                USB_STORE="gaokun-usb-store",
                HANDOFF_RETRY="gkh",
                LIVE_WAKE="gkl",
            )
            pkg.package.return_value = root, {}
            pkg.effective.return_value = {}
            pkg.usb_memory_adt.side_effect = package.usb_memory_adt
            pkg.adt_set_serial.side_effect = package.adt_set_serial
            pkg.flat_panel_default.side_effect = package.flat_panel_default
            pkg.flat_panel_adt.side_effect = package.flat_panel_adt

            dest = base / "export"
            cmd = [
                "esp_export",
                "--output", str(dest),
                "--package", folder.name,
                "--loader", str(loader),
                "--darwinboot", str(darwinboot),
                "--slbounce", str(slbounce),
                "--tcblaunch", str(tcb),
                "--serial", "GK3UNIT12345",
                "--mlb-serial", "GK3UNITMLB0001234",
            ]
            cmd.extend(options)
            fake_dt = types.SimpleNamespace(node=_adt_node)
            with (
                mock.patch.dict(sys.modules, {"device_package": pkg, "unixnu": types.SimpleNamespace(devicetree=fake_dt), "unixnu.devicetree": fake_dt}),
                mock.patch.object(sys, "argv", cmd),
            ):
                if expected is None:
                    with self.assertRaises(SystemExit) as error, mock.patch("sys.stderr"):
                        esp_export.main()
                    self.assertEqual(error.exception.code, 2)
                    self.assertFalse(dest.exists())
                    self.assertEqual((root / "kernel-d31.macho.adt").read_bytes(), source)
                    return
                esp_export.main()

            exported = package.props((dest / "kernel-d31.macho.adt").read_bytes())
            self.assertEqual((root / "kernel-d31.macho.adt").read_bytes(), source)
            self.assertEqual(exported["/device-tree/product"]["artwork-device-subtype"],
                             struct.pack("<I", expected))
            self.assertEqual((dest / "unixnu.toml").read_bytes(), menu)
            self.assertIn(esp_export.digest(dest / "kernel-d31.macho.adt"),
                          (dest / "SHA256SUMS").read_text())
            self.assertEqual(len(exported["/device-tree/chosen"]["darwinboot-memory-excluded"]), 2048)
            self.assertEqual(len(exported["/device-tree/chosen"]["darwinboot-memory-outside"]), 1024)
            self.assertEqual(
                struct.unpack("<QQ", exported["/device-tree/chosen"]["darwinboot-memory-outside-kept"]),
                (0xC6200000, 0x02400000),
            )
            self.assertEqual(exported["/device-tree"]["serial-number"], b"GK3UNIT12345\0")
            self.assertEqual(exported["/device-tree"]["mlb-serial-number"], b"GK3UNITMLB0001234\0")


if __name__ == "__main__":
    unittest.main()
