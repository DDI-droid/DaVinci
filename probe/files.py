# How many pixels of the pictures of real files differ from the first tree's: files.py <tree>...
import struct, sys
for kind in ("beside", "over"):
    first = open(f"files-{sys.argv[1]}-{kind}.bin", "rb").read()
    drawn = sum(first[i:i+8] != bytes(8) for i in range(0, len(first), 8))
    for tree in sys.argv[2:]:
        other = open(f"files-{tree}-{kind}.bin", "rb").read()
        apart = sum(first[i:i+8] != other[i:i+8] for i in range(0, len(first), 8))
        print(f"PASSFILES {kind}: {apart} of {drawn} drawn pixels are other than {sys.argv[1]}'s in {tree}")
