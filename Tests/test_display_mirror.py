"""Oizys may repair its own displays without breaking a native presentation."""
import subprocess

from Support import oizyscore as core
from Support.native_coverage import flags


def test_automatic_layout_protects_native_mirroring(tmp_path):
    binary = tmp_path / "mirror-test"
    subprocess.run(["xcrun", "clang", "-std=c11", "-fblocks", "-DOIZYS_DIAGNOSTICS=0",
                    *flags(binary), "-I", str(core.ROOT / "Sources/OizysCore/include"),
                    str(core.ROOT / "Tests/Support/display_mirror_test.c"),
                    "-framework", "CoreGraphics", "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
