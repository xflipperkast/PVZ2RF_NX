"""Reject unaudited SDK changes to the private fsdev/newlib descriptor ABI."""
import argparse
import hashlib
from pathlib import Path
import subprocess

# libnx 4.12.0-1, devkitA64 r30-1. Audit before replacing either fingerprint.
FSDEV_SHA256 = "8b75646d7fbff9b6ef26089898d9326f5bbea0261ae840afe42cb6f1635d855d"
IOSUPPORT_SHA256 = "750016fcdaf5cf5583fdd2387406edeb070c3a176d709c7f8f4c2ff25990b515"


def verify(sdk):
    sdk = Path(sdk)
    ar = sdk / "devkitA64/bin/aarch64-none-elf-ar"
    archive = sdk / "libnx/lib/libnx.a"
    implementation = subprocess.check_output([str(ar), "p", str(archive), "fs_dev.o"])
    header = sdk / "devkitA64/aarch64-none-elf/include/sys/iosupport.h"
    for name, data, expected in (("fs_dev.o", implementation, FSDEV_SHA256),
                                 ("sys/iosupport.h", header.read_bytes(), IOSUPPORT_SHA256)):
        actual = hashlib.sha256(data).hexdigest()
        if actual != expected:
            raise ValueError(f"Unaudited {name}: SHA-256 {actual}. "
                             "Follow docs/development/FSDEV_SDK_UPGRADE.md before building file_pin.c.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("sdk", type=Path, help="devkitPro root")
    args = parser.parse_args()
    try:
        verify(args.sdk)
    except (OSError, subprocess.CalledProcessError, ValueError) as error:
        parser.exit(1, f"fsdev SDK check: {error}\n")
    print("fsdev SDK check: audited libnx/newlib ABI")
