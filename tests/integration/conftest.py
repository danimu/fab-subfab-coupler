import sys
from pathlib import Path

import pytest

HERE = Path(__file__).parent
sys.path.insert(0, str(HERE))

from harness import COUPLER_BIN, TIMEOUTS, Scenario  # noqa: E402


@pytest.fixture(scope="session")
def require_build():
    """fail the whole run early if coupler is missing"""
    if not COUPLER_BIN.exists():
        pytest.exit(f"no coupler at {COUPLER_BIN} -- run scripts/setup.sh first", returncode=2)


@pytest.fixture(scope="function")
def make_scenario(tmp_path, require_build):
    created: list[Scenario] = []

    def make(**overrides) -> Scenario:
        inst = Scenario(tmp_path, **overrides)
        created.append(inst)
        return inst

    yield make

    for instance in created:
        instance.stop_all(timeout=TIMEOUTS["shutdown"])  # polite pass: coupler first, reverse order
        log_path = instance.save_merged_log()
        print(f"\n--- merged log saved to {log_path}, last 200 lines: ---")
        print("\n".join(instance.merged_log().splitlines()[-200:]))
        instance.close()
