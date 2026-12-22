import signal


from harness import TIMEOUTS, wait_until


def test_shipped_configs_smoke(make_scenario):
    """Start in demo.sh's order: simulators first (they own the ports), coupler last."""
    run = make_scenario()

    # Wait for the fab's startup lines
    fab = run.start_fab()
    fab.wait_for(r"gRPC server listening on", timeout=TIMEOUTS["simulator"])

    # Wait for the subfab's startup lines
    subfab = run.start_subfab()
    subfab.wait_for(r"abatement unit \d+: Modbus", timeout=TIMEOUTS["simulator"])

    # The coupler sees the unit, claims it, verifies control.
    coupler = run.start_coupler()
    coupler.wait_for(r"feed UP", timeout=TIMEOUTS["feed"])
    coupler.wait_for(r"control verified", timeout=TIMEOUTS["control"])

    # Shut down the way demo.sh does, and expect the documented sequence:
    mark_coupler, mark_subfab = coupler.mark(), subfab.mark()
    assert coupler.stop(sig=signal.SIGINT, timeout=TIMEOUTS["shutdown"]) == 0
    coupler.wait_for(r"coupler stopped", timeout=2)  # already captured; must be present
    coupler.wait_for(r"control released: claim = 0", after=mark_coupler, timeout=2)

    # Ground truth from the OTHER side (not the coupler's word for it):
    subfab.wait_for(r"control released", after=mark_subfab, timeout=2)
    wait_until(
        lambda: run.subfab_ctl(op="status")["owner"] == 0, timeout=2, message="unit owner is not 0 after the release"
    )
    wait_until(
        lambda: run.subfab_ctl(op="status")["state"] == "FULL",
        timeout=TIMEOUTS["unit_boot"],
        message="unit did not reach FULL after boot",
    )
    status = run.subfab_ctl(op="status")
    assert status["owner"] == 0, status
    assert status["state"] == "FULL"
