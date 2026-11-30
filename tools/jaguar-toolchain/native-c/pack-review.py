"""Package the cartridge and instructions with stable reviewer-facing names."""

import sys
from zipfile import ZIP_DEFLATED, ZipFile


if __name__ == "__main__":
    output, rom, instructions = sys.argv[1:]
    with ZipFile(output, "w", compression=ZIP_DEFLATED) as archive:
        archive.write(rom, "orbital-qa.j64")
        archive.write(instructions, "reviewer-readme.txt")
