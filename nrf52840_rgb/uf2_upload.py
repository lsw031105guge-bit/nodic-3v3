# Upload = convert firmware.hex to UF2 (Zephyr's uf2conv.py, family nRF52840)
# and copy it onto the Adafruit nRF52 bootloader drive.
# Put the XIAO into the bootloader first: double-tap RESET (the drive mounts).
# Override the volume path with UF2_VOLUME=/path if needed.
import glob, os, shutil, subprocess, time
Import("env")

FAMILY = "0xada52840"

def _find_volume():
    if os.environ.get("UF2_VOLUME"):
        return os.environ["UF2_VOLUME"]
    pats = ["/Volumes/*", "/media/*/*", "/run/media/*/*"]
    if os.name == "nt":
        pats = ["%s:\\" % c for c in "DEFGHIJKLMNOPQRSTUVWXYZ"]
    for p in pats:
        for v in glob.glob(p):
            info = os.path.join(v, "INFO_UF2.TXT")
            if os.path.isfile(info):
                return v
    return None

def _make_uf2(env):
    build = env.subst("$BUILD_DIR")
    hexf = os.path.join(build, "firmware.hex")
    uf2 = os.path.join(build, "firmware.uf2")
    pkg = env.PioPlatform().get_package_dir(
        env.BoardConfig().get("build.zephyr.package"))
    conv = os.path.join(pkg, "scripts", "build", "uf2conv.py")
    subprocess.check_call([env.subst("$PYTHONEXE"), conv, "-c", "-f", FAMILY,
                           "-o", uf2, hexf])
    return uf2

def uf2_upload(source, target, env):
    uf2 = _make_uf2(env)
    vol = None
    for i in range(30):
        vol = _find_volume()
        if vol:
            break
        if i == 0:
            print("Waiting for UF2 drive (double-tap RESET on the XIAO nRF52840)...")
        time.sleep(1)
    if not vol:
        print("UF2 drive not found")
        env.Exit(1)
    print("Copying %s -> %s" % (uf2, vol))
    shutil.copy(uf2, os.path.join(vol, "firmware.uf2"))
    print("Done, the board resets into the new firmware.")

env.Replace(UPLOADCMD=uf2_upload)
