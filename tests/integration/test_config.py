import subprocess

from harness import COUPLER_BIN, ROOT


def test_stray_argument_is_rejected(make_scenario, tmp_path):
    """simple config test case without all components needed"""
    proc = subprocess.run([str(COUPLER_BIN), "--poll-ms", "5"], capture_output=True, text=True, cwd=ROOT)
    assert proc.returncode == 2
    assert "usage" in proc.stderr
