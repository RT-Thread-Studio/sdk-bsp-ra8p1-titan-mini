"""Build the Titan Mini template or deployment with RT-Thread Studio's Env."""
import os
from pathlib import Path
import shutil
import subprocess
import sys


def build():
    root = Path(__file__).resolve().parents[1]
    os.chdir(root)
    # Eclipse resolves the Python command relative to its own installation.
    # Its process PATH does not necessarily contain SCons or an Arm compiler.
    ide = Path(sys.executable).parents[5]
    gcc = ide / "repo/Extract/ToolChain_Support_Packages/ARM/GNU_Tools_for_ARM_Embedded_Processors/13.3/bin"
    if not (gcc / "arm-none-eabi-gcc.exe").is_file():
        raise SystemExit(f"error: Install Arm GNU 13.3 in RT-Thread Studio SDK Manager ({gcc})")
    env = dict(os.environ, RTT_EXEC_PATH=str(gcc), PATH=str(gcc) + os.pathsep + os.environ["PATH"])
    env.pop("RTT_ROOT", None)
    env.pop("RTT_CC", None)
    env.pop("TITAN_SDK_ROOT", None)
    clean = sys.argv[1:] == ["-c"]
    if not clean and sys.argv[1:] not in ([], ["all"]):
        raise SystemExit("error: expected all or -c")
    debug = root / "Debug"
    elf, image = debug / "rtthread.elf", debug / "rtthread.hex"
    # Do not let Download pick up the previous image after a failed rebuild.
    for path in (image, elf, debug / "rtak-model.bin"):
        path.unlink(missing_ok=True)
    args = ["-c"] if clean else ["-j6"]
    result = subprocess.run([sys.executable, "-E", "-B", "-X", "utf8", "-m", "SCons", *args], env=env)
    if result.returncode:
        raise SystemExit("error: SCons build failed")
    if clean:
        return
    debug.mkdir(exist_ok=True)
    # SConstruct strips option settings and the external model from the HEX.
    # Only publish the download image after all companion files are ready.
    sys.path.insert(0, str(root))
    import rtconfig
    shutil.copyfile(root / "rtthread.elf", elf)
    if rtconfig.has_model(root):
        shutil.copyfile(root / "rtak-model.bin", debug / "rtak-model.bin")
        print("Titan Mini: copy Debug/rtak-model.bin to the SD card root.")
    shutil.copyfile(root / "rtthread.hex", image)
    print(f"Titan Mini: {image}")


if __name__ == "__main__":
    build()
