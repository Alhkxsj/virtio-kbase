#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build the transport tests against the same headers and flags as PanVK."""
import json
from pathlib import Path
import shlex
import subprocess
import tempfile

host = Path(__file__).resolve().parents[1]
mesa = host.parent / "mesa-virtio"
build = mesa / "build-virtio"
kmod = mesa / "src/panfrost/lib/kmod"
guest = kmod / "virtio/kbase_virtio.c"
libs = ["src/virtio/vdrm/liblibvdrm.a", "src/util/libmesa_util.a",
        "src/c11/impl/libmesa_util_c11.a"]


def run(*args):
    subprocess.run(args, cwd=build, check=True)


def main():
    if not (build / "compile_commands.json").exists():
        raise SystemExit("Run scripts/stage-guest.sh first")
    if (host / "include/kbase_proto.h").read_bytes() != (guest.parent / "kbase_proto.h").read_bytes():
        raise SystemExit("Guest and host protocol headers differ")
    run("ninja", "-C", host / "build", "libvirtio_kbase.a")
    run("ninja", *libs)
    db = json.loads((build / "compile_commands.json").read_text())
    entry = next(e for e in db if (Path(e["directory"]) / e["file"]).resolve() == guest)
    args = shlex.split(entry["command"])
    args = args[:args.index("-MD")]
    args += [f"-I{guest.parent}", f"-I{host / 'src'}", f"-I{host / 'include'}",
             "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections"]
    with tempfile.TemporaryDirectory(dir=host / "build") as temp:
        for name in ("busy", "bridge", "wait"):
            binary = Path(temp) / name
            extra = []
            if name == "bridge":
                extra = ["-Wl,--wrap=ioctl", "-Wl,--wrap=open", host / "build/libvirtio_kbase.a"]
            if name == "wait":
                extra = ["-Wl,--wrap=ioctl"]
            libraries = libs[1:] if name == "wait" else libs
            run(*args, host / f"tests/test_guest_{name}.c", guest, "-o", binary,
                *extra, *libraries, "-lpthread", "-ldrm", "-lm")
            run(binary)


if __name__ == "__main__":
    main()
