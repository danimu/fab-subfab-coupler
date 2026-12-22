# Simulators

The *coupler* needs two partners, and both are Python programs that run on their own, without the *coupler*. They are the reference for the interfaces of this prototype, not a model of a real device. The [root README](../README.md) has the overview, including the three levels of the *abatement unit* (FULL, SLEEP1, SLEEP2).

| File | What it is |
|---|---|
| `fab.py` | The *process tool*: a job queue, two chambers, recipes made of steps with and without process gas. Serves the EDA interface over gRPC on port 50051. |
| `eda_server.py` | The gRPC server part of the *process tool*: metadata, event subscription, report stream, resync. |
| `subfab.py` | The *abatement unit*: a scan-based controller behind Modbus TCP (port 5020) and a JSON-lines control plane (port 7020). Also sends the interlock signal to the *process tool*. |
| `simconfig.py` | A small schema validator for the YAML files: every key required, ranges checked, one message per problem, named by YAML path. |
| `simlog.py` | Logging in the same line format as the *coupler*. |

The gRPC interface is defined once in `proto/fab_eda.proto`. `scripts/generate_proto_py.sh` writes the Python stubs to `simulation/.proto-gen/`, which git does not track; `scripts/setup.sh` runs it.

```shell
python simulation/fab.py [config/fab_sim.yaml]
python simulation/subfab.py [config/subfab_sim.yaml | config/subfab_sim_demo.yaml]
```

## The process tool (`fab.py`)

A new job is submitted every `workload.job_every_s` seconds after the previous one was submitted (`first_job_at_s` for the first, `jobs: 0` for no end). A job runs `wafers_per_job` wafers through the two chambers, and every `clean_every_wafers` wafers a chamber runs the clean recipe. A recipe is a list of steps, each with a duration and a `gas` flag. Step times vary by `timing.jitter` with a fixed `seed`, so runs are repeatable.

The *process tool* announces its expected idle time as a vendor-specific event (`ExpectedIdleAnnounced`). This is an assumption of the showcase; see [What the showcase shows](../README.md#what-the-showcase-shows).

**Fault injection** (`faults:`, `-1` means off):

| Key | Effect |
|---|---|
| `skip_seq_at_s` | loses one report, so the *coupler* sees a gap in the sequence numbers |
| `deactivate_at_s` | deactivates the event plans |
| `idle_hint_error_s`, `idle_hint_error_from_s` | adds an error to the announced idle time from that time on (positive means too long, so the work starts earlier than announced) |
| `interlock_cut_at_s` | stops the interlock signal |

## The abatement unit (`subfab.py`)

The levels are FULL, SLEEP1 and SLEEP2 (plus STOP), each with a consumption profile (`levels:`), ramp-down and wake-up durations (`durations_s`) and a scan cycle (`scan.period_s`). A Modbus write only changes the input image and takes effect at the next scan, as on a real controller.

Register map for unit 1 (the full table is at the top of `subfab.py`):

| Registers | Content |
|---|---|
| input 0–7 | state, status bits (ready, fault, remote enabled, watchdog tripped, control held, in transition, scan overrun), target level, remaining transition time, heartbeat echo, control owner, fault code, scan counter |
| input 8–27 | consumption per medium (float32), totalizers (uint32), uptime |
| holding 100–102 | mode command (0 FULL, 1 SLEEP1, 2 SLEEP2), heartbeat, control claim |

**Claim and watchdog.** One master controls the unit at a time. The claim is bound to the TCP connection, and the owner ID survives a disconnect, so the same ID can reclaim. A foreign owner, remote control switched off and a write without a claim are all answered with the exception `0x03` (Illegal Data Value). The watchdog (`watchdog_timeout_s`) drops the claim and returns the unit to its default level if the heartbeat register stops changing.

**Timings.** `subfab_sim.yaml` has realistic times (SLEEP2: ramp-down 8 s, wake-up 30 s; watchdog 2 s). `subfab_sim_demo.yaml` has whole-second times for the demo (SLEEP2: 3 s and 4 s; watchdog 3 s). The ramp, recovery and consumption values in `coupler.yaml` must match the file the simulator runs with; the shipped `coupler.yaml` matches the demo file.

### Control plane

One JSON object per line on `network.control_port`, one reply per line. The tests use it to look at the unit from outside and to inject faults.

| `op` | Effect |
|---|---|
| `status` | state, target, owner, status bits, current values and totalizers |
| `start`, `stop`, `reset`, `trip` (`code`), `remote` (`on`) | what an operator does at the unit |
| `claim_as` (`id`) | a foreign master takes control and never sends a heartbeat |
| `fail`, `offline`, `ignore_commands`, `frozen` (`on`) | the unit answers with errors, stops answering, ignores writes, or halts its controller while Modbus still answers |
| `delay` (`ms`) | delays every Modbus reply |

```shell
echo '{"op": "status"}' | nc 127.0.0.1 7020
```

## Interlock

The *abatement unit* sends a 5-byte frame, a sequence number and one ready byte, to the *process tool* every `period_s`. When the interlock is on, the *process tool* starts a gas step only while the unit reports ready, and treats a missing signal as not ready. It is a software model of what is a hardwired contact in a real plant.

The interlock is switched off in the shipped configs (`interlock.enabled: false` in `fab_sim.yaml` and in both unit files); switch it on in both sides to use it.
