"""Build the FruitBasket compatibility test host with the public PS5 SDK."""
import argparse
import hashlib
import os
from pathlib import Path
import re
import subprocess
import sys


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sdk", required=True, type=Path)
    parser.add_argument("--llvm", required=True, type=Path)
    parser.add_argument("--nasm", required=True, type=Path)
    parser.add_argument("--leonida", action="store_true", help="Build without closed-phone native calls for use alongside LeonidaLoader")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[2]
    sdk = args.sdk.resolve()
    llvm = args.llvm.resolve()
    nasm = args.nasm.resolve()
    runtime = root / "sdk/runtime"
    host_build = root / "sdk/build"
    if args.leonida:
        host_build = host_build / "leonida"
    store = root / "apps/fruitbasket"
    store_build = store / "build"
    base_version = re.search(r'^#define FB_VERSION\s+"([^"]+)"', (runtime / "proto.h").read_text(), re.M)[1]
    revision = re.search(r"^FB_COMPAT_REV\s*:=\s*(\d+)", (root / "sdk/Makefile").read_text(), re.M)[1]
    suffix = "-leonida" if args.leonida else ""
    version = f"{base_version}-compat{revision}{suffix}"
    compiler = sorted(llvm.glob("clang-[0-9]*.exe"))[-1]
    environment = dict(os.environ, PYTHONUTF8="1")
    environment["PATH"] = os.pathsep.join((str(nasm.parent), environment["PATH"]))

    def run(arguments, *, cwd=root):
        subprocess.run([str(arg) for arg in arguments], cwd=cwd, env=environment, check=True)

    def build(output, sources, generated, libraries, defines=()):
        objects = []
        for index, source in enumerate(sources):
            obj = generated / f"compile-{index}.o"
            run([compiler, "--no-default-config", "-target", "x86_64-sie-ps5", "-isysroot", sdk,
                 "-isystem", sdk / "target/include", "-fno-stack-protector", "-fno-plt", "-femulated-tls",
                 "-fvisibility-nodllstorageclass=default", "-O2", "-Wall", "-Wno-unused-function",
                 "-I", runtime, "-I", generated, *defines, "-c", source, "-o", obj])
            objects.append(obj)
        run([llvm / "ld.lld.exe", "-m", "elf_x86_64", "-pie", "-T", sdk / "ldscripts/elf_x86_64.x",
             "--eh-frame-hdr", "-z", "max-page-size=0x4000", "-mllvm", "-emulated-tls",
             "--build-id=sha1", "--hash-style=gnu", "-o", output, *objects, sdk / "target/lib/crt1.o",
             "-L", sdk / "target/lib", "-L", sdk / "target/user/homebrew/lib",
             *libraries, "-lc", "-lSceLibcInternal", "-lSceNet", "-lkernel"])

    host_build.mkdir(parents=True, exist_ok=True)
    run([sys.executable, "layout.py", store_build], cwd=store)
    build(store_build / "fruitbasket.elf", [runtime / "client.c", store / "app.c", store / "net.c"],
          store_build, ["-lSceHttp", "-lSceSsl", "-lpthread", "-lSceSystemService", "-lSceUserService", "-lkernel_web"])
    run([sys.executable, "-c",
         "import sys; sys.path.insert(0, 'layout'); from phonekit import framework; framework.build(sys.argv[1])",
         host_build], cwd=root / "sdk")
    run([sys.executable, runtime / "mkcaves.py", host_build])
    run([sys.executable, root / "sdk/tools/embed.py", host_build / "store.h",
         f"STORE_ELF={store_build / 'fruitbasket.elf'}", f"STORE_JSON={store_build / 'app.json'}"])
    inputs = [*sorted(runtime.glob("*.h")), runtime / "host.c", runtime / "edit.c",
              host_build / "files.h", host_build / "caves.h", host_build / "store.h"]
    content_hash = hashlib.sha1()
    for source in inputs:
        content_hash.update(source.read_bytes())
    stamp = f"PHSTAMP:{content_hash.hexdigest()[:16]}:{int(max(source.stat().st_mtime for source in inputs))}"
    output = host_build / f"FruitBasket-compat{revision}{suffix}.elf"
    build(output, [runtime / "host.c"], host_build, ["-lkernel_sys"],
          [f"-DFB_LEONIDA_PROFILE={int(args.leonida)}", f'-DPHONED_VERSION="{version}"', f'-DFB_STAMP="{stamp}"'])
    (host_build / "phoned.version").write_text(version + "\n", encoding="ascii")
    print(f"Built {output.name} ({output.stat().st_size:,} bytes)")


if __name__ == "__main__":
    main()
