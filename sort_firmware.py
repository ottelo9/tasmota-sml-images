# sort_firmware.py - PIO post-script for the _ottelo envs.
#
# Tasmota's name-firmware.py / gzip-firmware.py put every image flat into
# build_output/firmware/. This moves the files of the env just built
# (<env>.bin, <env>.factory.bin, <env>.bin.gz) into ESP32/ or ESP8266/ below it,
# the same layout as ota_firmware/ in this repo. Listed last in extra_scripts,
# so its post action runs after the others on firmware.bin.
# make_tasmota_zips_extended.sh finds the files in either place.
Import("env")
import os
import sys
import pathlib

sys.path.insert(0, os.path.join(env.subst("$PROJECT_DIR"), "pio-tools"))
import tasmotapiolib


def sort_firmware(source, target, env):
    pioenv = env["PIOENV"]
    fw_dir = tasmotapiolib.get_final_bin_path(env).parent
    sub = "ESP32" if env["PIOPLATFORM"] == "espressif32" else "ESP8266"
    dst = fw_dir / sub
    dst.mkdir(parents=True, exist_ok=True)
    moved = []
    for ext in (".bin", ".factory.bin", ".bin.gz"):
        f = fw_dir / (pioenv + ext)
        if f.is_file():
            os.replace(str(f), str(dst / f.name))   # overwrites an older build
            moved.append(f.name)
    if moved:
        print("sort_firmware: " + ", ".join(moved) + " -> " + str(dst))


if "safeboot" not in env["PIOENV"]:
    action = env.Action(sort_firmware)
    action.strfunction = lambda target, source, env: ''
    env.AddPostAction("$BUILD_DIR/${PROGNAME}.bin", action)
