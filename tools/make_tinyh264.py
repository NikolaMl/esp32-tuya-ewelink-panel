#!/usr/bin/env python3
"""Pravi lib/tinyh264/esp32s3/libtinyh264.a iz Espressif-ove biblioteke (esp_h264, Apache 2.0).

    git clone --depth 1 https://github.com/espressif/esp-h264-component.git /negde/h264
    python3 tools/make_tinyh264.py /negde/h264/esp_h264

Kod se ne menja, samo raspored u memoriji:
  * funkcije koje rade za svaki blok slike idu u IRAM (inače se stalno čitaju iz fleša kroz keš od 16 KB),
    njihove tabele u DRAM;
  * heap_caps_*_prefer se zove h264_*_prefer (src/util/h264.cpp): male radne strukture idu u interni RAM.
"""
import glob, os, pathlib, shutil, subprocess, sys, tempfile

HOT = ("reconstruct", "intra_prediction", "inter_prediction", "cavlc", "transform", "vlc", "stream",
       "macroblock_layer", "deblocking", "image", "neighbour")
SKIP = ("h264bsdDecodeSliceDataMultiTask",)
src = pathlib.Path(sys.argv[1]).resolve()
out = pathlib.Path(__file__).resolve().parent.parent / "lib/tinyh264"
tc = glob.glob(os.path.expanduser("~/.platformio/packages/toolchain-xtensa-esp-elf/bin/"))[0] + "xtensa-esp32s3-elf-"
run = lambda *a, **k: subprocess.run([tc + a[0], *a[1:]], check=True, capture_output=True, text=True, **k).stdout

(out / "esp32s3").mkdir(parents=True, exist_ok=True)
(out / "include").mkdir(exist_ok=True)
shutil.copy(src / "LICENSE", out / "LICENSE")
for h in (src / "sw/libs/tinyh264_inc").glob("*.h"):
    shutil.copy(h, out / "include")
with tempfile.TemporaryDirectory() as t:
    run("ar", "x", str(src / "sw/libs/esp32s3/libtinyh264.a"), cwd=t)
    iram = dram = 0
    objs = sorted(os.listdir(t))
    for o in objs:
        args = [f"--redefine-sym=heap_caps_{f}_prefer=h264_{f}_prefer" for f in ("malloc", "calloc")]
        if o.split(".")[0].removeprefix("h264bsd_") in HOT:
            for line in run("objdump", "-h", "-w", o, cwd=t).splitlines():
                p = line.split()
                if len(p) < 3 or not p[0].isdigit() or p[1].split(".")[-1] in SKIP:
                    continue
                name, size = p[1], int(p[2], 16)
                kind, _, rest = name[1:].partition(".")
                if kind == "text" and size:
                    args.append(f"--rename-section={name}=.iram1.h264.{rest or o}"); iram += size
                elif kind == "literal" and size:
                    args.append(f"--rename-section={name}=.iram1.h264.{rest or o}.literal"); iram += size
                elif kind == "rodata" and size and ".str" not in name:
                    args.append(f"--rename-section={name}=.dram1.h264.{rest or o},alloc,load,data,contents"); dram += size
        run("objcopy", *args, "--strip-debug", o, cwd=t)
    lib = out / "esp32s3/libtinyh264.a"
    lib.unlink(missing_ok=True)
    run("ar", "rcsD", str(lib), *objs, cwd=t)
print(f"{lib}: {lib.stat().st_size // 1024} KB, IRAM {iram} B, DRAM {dram} B")
