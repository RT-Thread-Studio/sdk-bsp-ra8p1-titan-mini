"""Titan Mini CM85, Arm GNU Toolchain 13.3."""
import os
from pathlib import Path
import shutil

ARCH = 'arm'
CPU = 'cortex-m85'
CROSS_TOOL = PLATFORM = 'gcc'
PREFIX = 'arm-none-eabi-'
CC = AS = LINK = PREFIX + 'gcc'
CXX = PREFIX + 'g++'
AR = PREFIX + 'ar'
SIZE = PREFIX + 'size'
OBJDUMP = PREFIX + 'objdump'
OBJCPY = PREFIX + 'objcopy'
NM = PREFIX + 'nm'
EXEC_PATH = os.getenv('RTT_EXEC_PATH') or str(Path(shutil.which(CC) or CC).parent)
TARGET_EXT = 'elf'
DEVICE = ' -mcpu=cortex-m85 -mthumb -mfloat-abi=hard -ffunction-sections -fdata-sections'
CFLAGS = DEVICE + ' -Os -g1 -Dgcc -std=gnu11'
CXXFLAGS = DEVICE + ' -Os -g1 -Dgcc -std=c++17 -fno-rtti -fno-exceptions -fno-threadsafe-statics -fno-use-cxa-atexit'
AFLAGS = DEVICE + ' -c -x assembler-with-cpp -Wa,-mimplicit-it=thumb'
LFLAGS = DEVICE + ' -nostartfiles --specs=nano.specs --specs=nosys.specs'
LFLAGS += ' -Wl,--gc-sections,-Map=rtthread.map,-cref,-u,Reset_Handler -T board/linker_scripts/fsp.ld'
LFLAGS += ' -Wl,--wrap=get_fattime'
CPATH = LPATH = ''
POST_ACTION = ''


def has_model(root):
    """Support both the RT-AK CLI deployment and the Studio component."""
    return any((root / 'applications' / name / 'SConscript').is_file()
               for name in ('rt_ai_model', 'rt_ak_lib'))
