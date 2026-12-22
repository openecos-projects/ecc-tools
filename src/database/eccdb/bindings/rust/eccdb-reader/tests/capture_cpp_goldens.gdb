# SPDX-License-Identifier: MulanPSL-2.0
set pagination off
set disable-randomization off
python
import glob, os
destination_dir = os.environ["ECCDB_V3_GOLDEN_DIR"]
os.makedirs(destination_dir, exist_ok=True)
captured = set()

class Capture(gdb.Breakpoint):
    def stop(self):
        for name, prefix in (("bundle.edb", "golden"), ("benchmark.edb", "gcd")):
            for path in glob.glob("wp06b2-fixture-*/" + name):
                with open(path, "rb") as f:
                    header = f.read(64)
                    if header[:8] != b"ECCDB\x03\x00\x00":
                        continue
                    f.seek(int.from_bytes(header[48:56], "little") + 8)
                    codec = f.read(1)[0]
                    f.seek(0)
                    destination = os.path.join(destination_dir, prefix + "-" + ("none", "zstd", "zlib")[codec] + ".edb")
                    if destination not in captured:
                        captured.add(destination)
                        with open(destination, "wb") as out:
                            out.write(f.read())
                        print("Captured", destination)
        return False
Capture("eccdb::binary_v3::BinaryV3Archive::load")
end
run
