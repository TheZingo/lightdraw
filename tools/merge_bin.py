# PlatformIO extra script: after firmware.bin is built, combine bootloader,
# partition table, boot_app0 and the app into one image that is flashed at
# offset 0x0. Users can then flash a single file (esptool or a browser based
# flasher) without knowing the individual offsets. The offsets and files come
# from the platform itself, so they stay right when the platform changes.

Import("env")

import os


def merge_bin(source, target, env):
    build_dir = env.subst("$BUILD_DIR")
    output = os.path.join(build_dir, "lightdraw-%s-merged.bin" % env.subst("$PIOENV"))

    images = []
    for offset, image in env.get("FLASH_EXTRA_IMAGES", []):
        images += [offset, env.subst(image)]
    images += [env.subst("$ESP32_APP_OFFSET"), str(target[0])]

    env.Execute(
        env.VerboseAction(
            " ".join(
                [
                    '"$PYTHONEXE"',
                    '"$OBJCOPY"',
                    "--chip",
                    env.subst("$BOARD_MCU"),
                    "merge_bin",
                    "-o",
                    '"%s"' % output,
                    # keep the flash settings already written into bootloader.bin
                ]
                + ['"%s"' % i if not i.startswith("0x") else i for i in images]
            ),
            "Merging firmware into %s" % output,
        )
    )


env.AddPostAction("$BUILD_DIR/${PROGNAME}.bin", merge_bin)
