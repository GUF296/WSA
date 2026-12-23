"""Build and sign the single-request Piano Gunyah Windows probe."""
from argparse import ArgumentParser
from hashlib import sha256
import json
import os
from pathlib import Path
import subprocess
import tempfile
from zipfile import ZipFile

SOURCE = Path(__file__).resolve().parent
TMP = Path(tempfile.gettempdir())
IMAGE = "PianoGunyahRmProbe.sys"
SIGNER = "21825779F2BBA5E670C1F13D4778A43926D34405"
AUX_PACKAGE_SHA = "c91f748d805909294c6d83e3ce921bbd86e090cbcfe2673695b10b4e7cb3eb14"
AUX_PACKAGE_ENTRY = "c/Lib/10.0.28000.0/km/ARM64/aux_klib.lib"


def require(condition, message):
    if not condition:
        raise ValueError(message)


def hash_file(path):
    return sha256(path.read_bytes()).hexdigest()


def build(llvm, msvc, kit, aux, output, live_instance, gpu_instance=False, *, sign=True):
    require(not output.exists(), "Choose an unused output directory")
    require(hash_file(aux) == AUX_PACKAGE_SHA, "Unexpected WDK archive for Aux_Klib")
    if gpu_instance:
        image, defines = "PianoGunyahRmProbeGpu.sys", ["/DPG_GPU_INSTANCE=1"]
    elif live_instance:
        image, defines = "PianoGunyahRmProbeLive.sys", ["/DPG_LIVE_INSTANCE=1"]
    else:
        image, defines = IMAGE, []
    with tempfile.TemporaryDirectory(prefix="PianoRmProbe-") as scratch:
        work = Path(scratch)

        def run(program, *args):
            process = subprocess.run([str(program), *map(str, args)], cwd=work,
                                     capture_output=True, text=True, timeout=60)
            if process.returncode:
                raise RuntimeError(process.stdout + process.stderr)
            return process.stdout + process.stderr

        with ZipFile(aux) as archive:
            (work / "aux_klib.lib").write_bytes(archive.read(AUX_PACKAGE_ENTRY))
        inc = kit / "Include/10.0.26100.0"
        lib = kit / "Lib/10.0.26100.0/km/ARM64"
        host = os.environ.get("PROCESSOR_ARCHITEW6432", os.environ.get("PROCESSOR_ARCHITECTURE", ""))
        host_bins = ("Hostarm64", "Hostx64") if host.upper() == "ARM64" else ("Hostx64", "Hostarm64")
        msvc_bin = next((msvc / "bin" / name / "arm64" for name in host_bins
                         if (msvc / "bin" / name / "arm64/cl.exe").is_file()), None)
        require(msvc_bin is not None, "Missing MSVC ARM64 target tools")
        sources = ("driver", "guest-rm", "guest-scm", "guest-host", "guest-log", "guest-display", "guest-block", "guest-block-pci", "guest-gpu", "guest-vsock", "guest-console")
        for stem in sources:
            run(msvc_bin / "cl.exe", "/nologo", "/c", "/TC", "/std:c17", "/Zc:preprocessor-",
                "/wd4005", "/wd4083", "/kernel", "/O2", "/GS", "/guard:cf", "/Zl", "/W3",
                "/D_ARM64_=1", "/DNTDDI_VERSION=0x0A00000C", "/D_WIN32_WINNT=0x0a00", *defines,
                *["/I" + str(inc / item) for item in ("km", "shared", "km/crt")],
                "/I" + str(msvc / "include"), SOURCE / (stem + ".c"), "/Fo" + stem + ".obj")
        run(llvm / "clang.exe", "--target=aarch64-pc-windows-msvc", "-c", SOURCE / "hvc.S", "-o", "hvc.obj")
        run(msvc_bin / "link.exe", "/nologo", "/kernel", "/driver", "/machine:arm64", "/nodefaultlib",
            "/subsystem:native,10.0", "/entry:GsDriverEntry", "/guard:cf", "/dynamicbase",
            "/osversion:10.0", "/version:10.0", "/incremental:no", "/nxcompat", "/integritycheck",
            "/release", "/opt:ref", "/opt:icf", "/Brepro", "/section:INIT,d",
            "/merge:_TEXT=.text", "/merge:_PAGE=PAGE", "/out:" + image, "/libpath:" + str(lib),
            *[stem + ".obj" for stem in sources], "hvc.obj", "aux_klib.lib", "ntoskrnl.lib", "hal.lib", "wdmsec.lib",
            "bufferoverflowfastfailk.lib", "libcntpr.lib")
        binary = work / image
        audit = run(llvm / "llvm-readobj.exe", "--file-headers", "--coff-imports", "--unwind", binary)
        require(all(x in audit for x in ("IMAGE_FILE_MACHINE_ARM64", "IMAGE_SUBSYSTEM_NATIVE",
                                         "IMAGE_DLL_CHARACTERISTICS_FORCE_INTEGRITY",
                                         "ZwQuerySystemInformation", "ExAllocatePool2")),
                "Unexpected ARM64 driver ABI or imports")
        asm = run(llvm / "llvm-objdump.exe", "--disassemble", "hvc.obj")
        require(asm.count("\thvc\t#0") == 2 and asm.count("\tsmc\t#0") == 1 and "CurrentEL" in asm and
                "x18" not in asm, "Unexpected SMCCC wrapper")
        unsigned = hash_file(binary)
        if sign:
            signing = kit / "bin/10.0.26100.0/arm64/signtool.exe"
            run(signing, "sign", "/fd", "sha256", "/sha1", SIGNER, binary)
            verification = run(signing, "verify", "/pa", binary)
            require("Successfully verified" in verification, "Signature verification")

        output.mkdir(parents=True, exist_ok=False)
        (output / image).write_bytes(binary.read_bytes())
        if sign:
            for file in ("Run-PianoGunyahRmProbe.ps1", "Read-WSABootPacket.ps1", "WsaGfxstream.cs",
                         "WsaGfxstreamBridge.cs", "WsaDirectFrame.cs", "WsaDisplayPresenter.cs"):
                (output / file).write_bytes((SOURCE / file).read_bytes())
        report = {
            "Image": image,
            "UnsignedDriverSha256": unsigned,
            "SignedDriverSha256": hash_file(binary) if sign else None,
            "SignatoryThumbprint": SIGNER if sign else None,
            "Validated": "ARM64 kernel PE, expected imports, SMCCC wrapper" +
                         (", test signature" if sign else " (unsigned, build check only)"),
            "Request": "Gunyah RM and serial guest probe",
        }
        (output / "Build.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        print(json.dumps(report, indent=2))


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--unsigned", action="store_true",
                        help="Build and audit the driver without accessing a certificate or packaging a launcher")
    instance = parser.add_mutually_exclusive_group()
    instance.add_argument("--live-instance", action="store_true",
                          help="Use the fixed alternate identity beside a quarantined probe")
    instance.add_argument("--gpu-instance", action="store_true",
                          help="Use the separate identity for VirtIO GPU tests")
    parser.add_argument("--llvm", type=Path, default=Path("C:/Program Files/LLVM/bin"))
    parser.add_argument("--msvc", type=Path, default=Path(os.environ["LOCALAPPDATA"]) /
                        "PianoGpuVerification/native-kit/msvc/VC/Tools/MSVC/14.44.35207")
    parser.add_argument("--wdk", type=Path, default=TMP / "PianoWdkCheck/c")
    parser.add_argument("--aux-wdk", type=Path, default=TMP / "Piano-OEM-Dolby-1213/WDK28000.nupkg")
    opts = parser.parse_args()
    build(opts.llvm.resolve(), opts.msvc.resolve(), opts.wdk.resolve(), opts.aux_wdk.resolve(),
          opts.out.resolve(), opts.live_instance, opts.gpu_instance, sign=not opts.unsigned)
