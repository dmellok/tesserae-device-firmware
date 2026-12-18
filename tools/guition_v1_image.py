"""Keep the original-panel P4 application's chip revision range in the image.

The pinned PlatformIO builder invokes elf2image without ESP-IDF's revision
flags. Its default upper bound of 65535 also admits incompatible v3 silicon.
"""
import json
from pathlib import Path

Import("env")

config = json.loads((Path(env.subst("$BUILD_DIR")) / "config" / "sdkconfig.json").read_text())
low, high = config["ESP32P4_REV_MIN_FULL"], config["ESP32P4_REV_MAX_FULL"]
if not (low <= 103 <= high < 300 and config["SPIRAM_SPEED"] == 200):
    raise ValueError("Guition V1 requires a pre-v3 ESP32-P4 build with 200 MHz PSRAM")

action = env["BUILDERS"]["ElfToBin"].action
if "elf2image " not in action.cmd_list:
    raise ValueError("Unable to apply the Guition V1 revision limits")
action.cmd_list = action.cmd_list.replace(
    "elf2image ", f"elf2image --min-rev-full {low} --max-rev-full {high} ", 1
)
