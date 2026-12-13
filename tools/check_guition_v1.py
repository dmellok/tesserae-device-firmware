"""Check a PlatformIO Guition V1 output before staging it. No device access."""
import hashlib
import json
from pathlib import Path
import struct
import sys


def check(folder: Path) -> None:
    # PlatformIO's config reflects the resolved dependencies and the pins
    # actually compiled, including any stale per-environment sdkconfig.
    config = folder / "config" / "sdkconfig.json"
    if config.exists():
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
        b"ota_0": (0, 16, 0x20000, 0x400000),
        b"ota_1": (0, 17, 0x420000, 0x400000),
        b"scene": (1, 64, 0x830000, 0x40000),
    }.items():
        if slots.get(name) != entry:
            raise ValueError(f"Unexpected Tesserae partition {name!r}")
    print(f"{folder.name}: verified {len(raw)} byte app, P4 v1.3, original LCD, native partitions")


if __name__ == "__main__":
    check(Path(sys.argv[1]))
