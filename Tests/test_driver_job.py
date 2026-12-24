"""Run a fake driver as a real launchd job, under a throwaway label and with no dock."""
import os
import pathlib
import plistlib
import subprocess
import time
import uuid

import pytest
from Support.native_coverage import flags

ROOT = pathlib.Path(__file__).resolve().parent.parent
DOMAIN = f"gui/{os.getuid()}"

pytestmark = pytest.mark.skipif(
    subprocess.run(["/bin/launchctl", "print", DOMAIN], capture_output=True).returncode != 0,
    reason="no login session for launchd jobs")

DRIVER = '''#!/bin/sh
echo "up $$ parent $PPID $*"
trap 'sleep 1; echo "down $$"; exit 0' TERM
for argument in "$@"; do case "$argument" in --owner-pid=*) owner="${argument#--owner-pid=}";; esac; done
while [ -z "$owner" ] || kill -0 "$owner" 2>/dev/null; do sleep 0.1; done
echo "owner gone $$"
'''


@pytest.fixture(scope="module")
def runner(tmp_path_factory):
    directory = tmp_path_factory.mktemp("driver-job")
    binary = directory / "test"
    subprocess.run(["xcrun", "swiftc", "-parse-as-library", "-module-cache-path", str(directory / "modules"),
                    str(ROOT / "Sources/OizysApp/DriverJob.swift"), str(ROOT / "Tests/Support/driver_job_test.swift"),
                    *flags(binary, swift=True), "-o", str(binary)], check=True, timeout=120)
    return binary


@pytest.fixture
def label():
    name = "org.oizys.test." + uuid.uuid4().hex
    yield name
    subprocess.run(["/bin/launchctl", "bootout", f"{DOMAIN}/{name}"], capture_output=True)


def loaded(label):
    return subprocess.run(["/bin/launchctl", "print", f"{DOMAIN}/{label}"], capture_output=True).returncode == 0


def run(runner, mode, label, directory, script=DRIVER):
    driver = directory / "driver"
    driver.write_text(script)
    driver.chmod(0o700)
    return subprocess.run([str(runner), mode, label, str(directory)], capture_output=True, text=True, timeout=40)


def log(directory):
    return (directory / "logs/service.log").read_text()


def test_driver_runs_under_launchd_and_can_be_restarted_at_once(runner, label, tmp_path):
    result = run(runner, "stop", label, tmp_path)
    assert result.stdout.strip() == "PASS", result.stdout + result.stderr
    assert log(tmp_path).count("parent 1 serve --owner-pid=") == 2
    assert log(tmp_path).count("down ") == 2
    assert not loaded(label)


@pytest.mark.parametrize("mode,script", [
    ("early-stop", DRIVER), ("refused", "#!/bin/sh\necho refused\nexit 1\n"), ("child", DRIVER)])
def test_every_ending_is_reported_once(runner, label, tmp_path, mode, script):
    result = run(runner, mode, label, tmp_path, script)
    assert result.stdout.strip() == "PASS", result.stdout + result.stderr
    assert not loaded(label)


def test_missing_driver_is_reported(runner, label, tmp_path):
    result = subprocess.run([str(runner), "refused", label, str(tmp_path)],
                            capture_output=True, text=True, timeout=40)
    assert result.stdout.strip() == "PASS", result.stdout + result.stderr


def test_driver_left_by_a_crashed_app_stops_and_is_replaced(runner, label, tmp_path):
    crashed = run(runner, "crash-owner", label, tmp_path)
    assert crashed.returncode == -9, crashed.stdout
    deadline = time.monotonic() + 5
    while "owner gone" not in log(tmp_path) and time.monotonic() < deadline:
        time.sleep(0.05)
    assert "owner gone" in log(tmp_path)
    # The dead app never unloaded its label; the next one has to take it over.
    assert loaded(label)
    assert run(runner, "refused", label, tmp_path, "#!/bin/sh\n").stdout.strip() == "PASS"


def test_leftover_driver_that_is_slow_to_stop_is_waited_for(runner, label, tmp_path):
    driver = tmp_path / "driver"
    driver.write_text(DRIVER)
    driver.chmod(0o700)
    old = tmp_path / "old.plist"
    old_log = tmp_path / "old.log"
    old.write_bytes(plistlib.dumps({"Label": label, "ProgramArguments": [str(driver), "old"],
                                    "RunAtLoad": True, "StandardOutPath": str(old_log)}))
    subprocess.run(["/bin/launchctl", "bootstrap", DOMAIN, str(old)], check=True)
    deadline = time.monotonic() + 5
    while not (old_log.exists() and "up" in old_log.read_text()) and time.monotonic() < deadline:
        time.sleep(0.05)
    result = run(runner, "stop", label, tmp_path)
    assert result.stdout.strip() == "PASS", result.stdout + result.stderr
    assert "down" in old_log.read_text()
