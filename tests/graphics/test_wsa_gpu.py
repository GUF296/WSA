# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run the VirtIO GPU parser in userspace with no WDK, driver or VM.

Use an ARM64 VS/LLVM developer shell with INCLUDE and LIB set for the target:
    python test_wsa_gpu.py
    python test_wsa_gpu.py --compiler cl.exe
"""

import argparse
from pathlib import Path
import shutil
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", default="clang-cl.exe")
    args = parser.parse_args()
    cc = shutil.which(args.compiler)
    if not cc:
        parser.error(f"{args.compiler} not found in PATH. Use a developer shell.")
    root = Path(__file__).resolve().parent
    code = (root / "guest-gpu.c").read_text(encoding="utf-8-sig")
    header = '#include "guest-private.h"'
    if code.count(header) != 1:
        raise RuntimeError("The kernel header changed. Check the test preamble.")
    with tempfile.TemporaryDirectory(prefix="wsa-gpu-") as tmp:
        work = Path(tmp)
        (work / "guest-gpu-under-test.c").write_text(code.replace(header, ""), encoding="utf-8")
        shutil.copyfile(root / "Test-WSAGpu.c", work / "Test-WSAGpu.c")
        command = [cc, "/nologo", "/std:c17", "/W3", "/O2", "/MT", "/UNDEBUG"]
        if Path(cc).name.lower().startswith("clang-cl"):
            command.append("/clang:-fuse-ld=lld")
        subprocess.run([*command, "Test-WSAGpu.c", "/link", "/out:Test-WSAGpu.exe"],
                       cwd=work, check=True)
        subprocess.run([str(work / "Test-WSAGpu.exe")], cwd=work, timeout=60, check=True)


if __name__ == "__main__":
    main()
