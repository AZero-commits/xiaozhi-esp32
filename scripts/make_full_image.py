"""Builds ONE flashable image: Xiaozhi build (bootloader + partition table + assets + Xiaozhi in ota_0)
plus 32Boot in the factory partition.  Run from the repo root after both builds.
Output: releases/t-embed-32boot-full.bin   (flash at 0x0:  esptool.py write_flash 0x0 file.bin)"""
import json, os, struct, subprocess, sys

B = "build"
BOOT32 = os.path.join("32boot", "build", "32boot.bin")
fa = json.load(open(os.path.join(B, "flasher_args.json")))
files = {int(k, 16): v for k, v in fa["flash_files"].items()}

# read the partition table that Xiaozhi was built with
raw = open(os.path.join(B, "partition_table", "partition-table.bin"), "rb").read()
parts = {}
for i in range(0, len(raw) - 32, 32):
    e = raw[i:i + 32]
    if e[:2] != b"\xaa\x50":
        break
    parts[e[12:28].split(b"\0")[0].decode()] = struct.unpack("<I", e[4:8])[0]
if "factory" not in parts or "ota_0" not in parts:
    sys.exit("partition table has no factory / ota_0")

app_off = int(fa["app"]["offset"], 16)
app_file = files.pop(app_off)            # idf puts the app into the FIRST app partition (factory) - move it to ota_0
files[parts["ota_0"]] = app_file
files[parts["factory"]] = os.path.relpath(BOOT32, B)

os.makedirs("releases", exist_ok=True)
out = os.path.join("releases", "t-embed-32boot-full.bin")
fs = fa.get("flash_settings", {})
cmd = [sys.executable, "-m", "esptool", "--chip", "esp32s3", "merge_bin", "-o", os.path.abspath(out),
       "--flash_mode", fs.get("flash_mode", "dio"), "--flash_freq", fs.get("flash_freq", "80m"),
       "--flash_size", fs.get("flash_size", "16MB")]
for off in sorted(files):
    cmd += [hex(off), files[off]]
print(" ".join(cmd))
subprocess.check_call(cmd, cwd=B)
print("wrote", out)
