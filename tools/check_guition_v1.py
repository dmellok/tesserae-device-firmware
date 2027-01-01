"""Check a PlatformIO Guition V1 output before staging it. No device access."""
from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path
import re
import struct
import subprocess


def check_ota(folder: Path, raw: bytes, kind: str) -> None:
    # The signing job derives the descriptor's device_kind from the matrix.
    if kind != "guition_jc8012p4a1_v1" or kind.encode() + b"\0" not in raw:
        raise ValueError(f"Unexpected Guition V1 OTA kind {kind!r}")
    # Without this file the release merger assumes a single app at 0x10000.
    if (folder / "ota_data_initial.bin").read_bytes() != b"\xff" * 0x2000:
        raise ValueError("Expected blank OTA selection data for the first USB flash")

    # Inspect the linked program. Every board compiles the OTA sources, even
    # when the heartbeat has no update path and the linker drops them.
    cache = (folder / "CMakeCache.txt").read_text()
    nm = re.search(r"^CMAKE_NM:FILEPATH=(.+)$", cache, re.MULTILINE)
    if not nm:
        raise ValueError("No target nm in the CMake cache")
    symbols = subprocess.check_output(
        [nm.group(1), "-g", "--defined-only", folder / "firmware.elf"], text=True
    )
    names = {line.split()[-1] for line in symbols.splitlines() if line.strip()}
    for name in (
        "ota_descriptor_check",
        "ota_install_apply",
        "ota_boot_confirm_if_pending",
        "esp_ota_mark_app_valid_cancel_rollback",
        "ota_report_fill",
    ):
        if name not in names:
            raise ValueError(f"Missing OTA entry point {name}")


def check(folder: Path, ota_kind: str | None = None) -> None:
    # PlatformIO's config reflects the resolved dependencies and the pins
    # actually compiled, including any stale per-environment sdkconfig.
    config = folder / "config" / "sdkconfig.json"
    if config.exists() or ota_kind is not None:
        values = json.loads(config.read_text())
        expected = {
            "ESP_HOSTED_CP_TARGET_ESP32C6": True,
            "ESP_HOSTED_AUTO_CALL_INIT_BEFORE_APP_MAIN": False,
            "ESP_HOSTED_HOST_RESET_GPIO": 54,
            "ESP_HOSTED_HOST_SDIO_SLOT": 1,
            "ESP_HOSTED_HOST_SDIO_CLK_KHZ": 40000,
            "ESP_HOSTED_HOST_SDIO_BUS_WIDTH": 4,
            "ESP_HOSTED_HOST_SDIO_PIN_CLK": 18,
            "ESP_HOSTED_HOST_SDIO_PIN_CMD": 19,
            "ESP_HOSTED_HOST_SDIO_PIN_D0": 14,
            "ESP_HOSTED_HOST_SDIO_PIN_D1": 15,
            "ESP_HOSTED_HOST_SDIO_PIN_D2": 16,
            "ESP_HOSTED_HOST_SDIO_PIN_D3": 17,
        }
        if ota_kind is not None:
            expected.update({
                "BOOTLOADER_APP_ROLLBACK_ENABLE": True,
                "BOOTLOADER_OFFSET_IN_FLASH": 0x2000,
                "PARTITION_TABLE_OFFSET": 0x8000,
                "ESPTOOLPY_FLASHSIZE": "16MB",
                "MBEDTLS_CERTIFICATE_BUNDLE": True,
                "MBEDTLS_EXTERNAL_MEM_ALLOC": True,
            })
        for name, value in expected.items():
            if values.get(name) != value:
                raise ValueError(f"Unexpected {name}: {values.get(name)} (wanted {value})")

    raw = (folder / "firmware.bin").read_bytes()
    if len(raw) > 0x400000 or raw[0] != 0xE9:
        raise ValueError("Invalid app image or too large for the 4 MiB slot")
    if hashlib.sha256(raw[:-32]).digest() != raw[-32:]:
        raise ValueError("Invalid application digest")
    chip, low, high = struct.unpack_from("<HxHH", raw, 12)
    if chip != 18 or not low <= 103 <= high < 300:
        raise ValueError(f"Unexpected chip {chip} or revision range {low}..{high}")

    # Original JC8012P4A1, 193 consecutive command/argument pairs as captured
    # from both slots of a working EspControl v2.18.1 unit, excluding DCS tail.
    start = raw.find(bytes.fromhex("e000 e193 e265 e3f8 8001 e001 0000 0139"))
    expected = "b789772ce54a38c5f85c9451fba7c883753a700151f6c0259c2454444eff3d11"
    if start < 0 or hashlib.sha256(raw[start:start + 386]).hexdigest() != expected:
        raise ValueError("Original display register table missing or changed")

    table = (folder / "partitions.bin").read_bytes()
    slots = {}
    for off in range(0, len(table), 32):
        magic, kind, subtype, address, size, label = struct.unpack_from("<HBBII16s", table, off)
        if magic != 0x50AA:
            break
        slots[label.rstrip(b"\x00")] = (kind, subtype, address, size)
    for name, entry in {
        b"otadata": (1, 0, 0x10000, 0x2000),
        b"ota_0": (0, 16, 0x20000, 0x400000),
        b"ota_1": (0, 17, 0x420000, 0x400000),
        b"scene": (1, 64, 0x830000, 0x40000),
    }.items():
        if slots.get(name) != entry:
            raise ValueError(f"Unexpected Tesserae partition {name!r}")
    if ota_kind is not None:
        check_ota(folder, raw, ota_kind)
    print(f"{folder.name}: verified {len(raw)} byte app, P4 v1.3, original LCD, native partitions")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path)
    parser.add_argument("--ota-kind", help="also check the release target against the signing kind")
    args = parser.parse_args()
    check(args.folder, args.ota_kind)
