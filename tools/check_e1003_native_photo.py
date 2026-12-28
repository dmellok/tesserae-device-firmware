"""Verify the combined E1003 image with the toolchain that built it."""
from pathlib import Path
import re
import subprocess
import sys


def check(folder: Path) -> None:
    cache = (folder / "CMakeCache.txt").read_text()
    tool = re.search(r"^CMAKE_OBJDUMP:FILEPATH=(.+)$", cache, re.MULTILINE)
    if not tool:
        raise ValueError("No target objdump in the CMake cache")
    symbols = subprocess.check_output(
        [tool.group(1), "-t", folder / "firmware.elf"], text=True
    )
    names = {line.split()[-1] for line in symbols.splitlines() if line.strip()}
    for name in ("native_run", "ble_photo_mode_set", "ble_photo_begin", "ble_photo_finish"):
        if name not in names:
            raise ValueError(f"Missing firmware entry point {name}")
    if {"ota_install_apply", "ota_report_fill"} & names:
        raise ValueError("Unexpected OTA support in experimental firmware")

    # GCC adds a suffix to the function-local static nb in bundle_sync().
    for name in ("s_man", "s_bundle", "nb"):
        pattern = rf"\.ext_ram\.bss\s+[0-9a-f]+\s+{name}(?:[.$]\d+)?$"
        if not re.search(pattern, symbols, re.MULTILINE):
            raise ValueError(f"Expected {name} in external BSS")


if __name__ == "__main__":
    check(Path(sys.argv[1]))
