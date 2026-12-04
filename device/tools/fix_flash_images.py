"""Relocate the Arduino boot_app0 image to the plan's otadata partition.

The framework always flashes boot_app0.bin at 0xe000. The plan's partition
table puts NVS at 0x9000..0x19000, so 0xe000 falls inside NVS and corrupts it.
otadata lives at 0x19000 instead. The boot_app0 blob initialises otadata to
select the first OTA slot, so flash it there (its size is exactly 0x2000).
"""

Import("env")  # noqa: F821

OLD_OFFSET = "0xe000"
NEW_OFFSET = "0x19000"


def relocate(offset):
    return NEW_OFFSET if str(offset).lower() == OLD_OFFSET else offset


images = env.get("FLASH_EXTRA_IMAGES", [])  # noqa: F821
env.Replace(  # noqa: F821
    FLASH_EXTRA_IMAGES=[(relocate(offset), path) for offset, path in images]
)

# The esptool UPLOADERFLAGS have already been assembled from the list above,
# so relocate the offset/path pair there as well.
flags = list(env.get("UPLOADERFLAGS", []))  # noqa: F821
rewritten = []
for item in flags:
    rewritten.append(relocate(item) if str(item).lower() == OLD_OFFSET else item)
env.Replace(UPLOADERFLAGS=rewritten)  # noqa: F821
