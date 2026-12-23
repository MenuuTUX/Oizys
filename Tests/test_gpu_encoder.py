"""The Metal encoder must put exactly the C encoder's bytes on the wire."""
import subprocess

import pytest

from Support import oizyscore as core
from Support.native_coverage import flags


def test_metal_encoder_matches_the_c_encoder(tmp_path):
    binary = tmp_path / "gpu-test"
    subprocess.run(["xcrun", "clang", "-std=gnu11", "-O2", "-fblocks", *flags(binary),
                    "-I", str(core.ROOT / "Sources/OizysCore/include"),
                    str(core.ROOT / "Tests/Support/gpu_test.c"), str(core.LIBRARY_PATH),
                    "-framework", "CoreFoundation", "-framework", "IOSurface",
                    "-Wl,-rpath," + str(core.LIBRARY_PATH.parent), "-o", str(binary)], check=True)
    result = subprocess.run([str(binary), "40"], capture_output=True, text=True)
    if result.returncode == 77:
        pytest.skip("no Metal device")
    assert result.returncode == 0, result.stdout + result.stderr
