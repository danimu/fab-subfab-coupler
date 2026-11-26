#!/usr/bin/env python3
"""
fab_sim.py - simulated process tool for Loop Lab link A (tool -> coupler), EDA interface.

One tool with a FIFO job queue, one transfer robot and two parallel, identical
chambers (PM1, PM2), exposed as an EDA-like gRPC server on port 50051
(eda_server.py; needs grpcio + the generated code, see README).

Python 3.8+. Run:  python3 simulation/fab.py [config/fab_sim.yaml]
"""

import asyncio
import datetime as dt
import itertools
import random
import time

import eda_server
import simconfig as sc
import simlog as sl
import sys

# ---------------------------------------------------------------- configuration
POS = sc.Num(0.0, lo_open=True)
SCHEMA = {
    "network": {"host": sc.Str(), "eda_port": sc.Int(1, 65535)},
    "chambers": sc.List_(sc.Str(), min_len=1),
    "recipes": sc.Map(
        {
            "gas_flow_sccm": sc.Num(0.0),
            "steps": sc.List_({"name": sc.Str(), "duration_s": POS, "gas": sc.Bool()}, min_len=1),
        },
        min_len=1,
    ),
    "sequence": {
        "seq_recipe": sc.Str(),
        "product_recipe": sc.Str(),
        "clean_recipe": sc.Str(),
        "clean_every_wafers": sc.Int(1),
    },
    "timing": {
        "setup_s": sc.Num(0.0),
        "exchange_s": sc.Num(0.0),
        "jitter": sc.Num(0.0, 1.0),
        "seed": sc.Int(),
    },
    "workload": {
        "first_job_at_s": sc.Num(0.0),
        "job_every_s": POS,
        "jobs": sc.Int(0),
        "wafers_per_job": sc.Int(1),
    },
    "log": {"level": sc.Str(tuple(sl.LEVELS)), "file": sc.Str(allow_empty=True)},
    "faults": {"skip_seq_at_s": sc.Num(-1.0), "deactivate_at_s": sc.Num(-1.0)},
}


def cross_checks(doc):
    errs = []
    for key in ("product_recipe", "clean_recipe"):
        if doc["sequence"][key] not in doc["recipes"]:
            errs.append("sequence.%s: unknown recipe %r" % (key, doc["sequence"][key]))
    return errs


class Config:
    """Validated view of a fab_sim YAML document; also what eda_server reads (host, eda_port, faults)."""

    def __init__(self, doc):
        self.host = doc["network"]["host"]
        self.eda_port = doc["network"]["eda_port"]
        self.chambers = list(doc["chambers"])
        # a chamber recipe is an ordered list of steps: (name, nominal seconds, process gas?)
        self.recipes = {
            name: [(step["name"], float(step["duration_s"]), step["gas"]) for step in recipe["steps"]]
            for name, recipe in doc["recipes"].items()
        }
        self.gas_flow_sccm = {name: float(recipe["gas_flow_sccm"]) for name, recipe in doc["recipes"].items()}
        sequence, timing, workload, faults = doc["sequence"], doc["timing"], doc["workload"], doc["faults"]
        self.seq_recipe, self.product_recipe = sequence["seq_recipe"], sequence["product_recipe"]
        self.clean_recipe, self.clean_every = (
            sequence["clean_recipe"],
            sequence["clean_every_wafers"],
        )
        self.setup_s, self.exchange_s = float(timing["setup_s"]), float(timing["exchange_s"])
        self.jitter, self.seed = float(timing["jitter"]), timing["seed"]
        self.first_job, self.job_every = float(workload["first_job_at_s"]), float(workload["job_every_s"])
        self.jobs, self.wafers = workload["jobs"], workload["wafers_per_job"]
        self.log_level, self.log_file = doc["log"]["level"], doc["log"]["file"]
        self.skip_seq_at = faults["skip_seq_at_s"] if faults["skip_seq_at_s"] >= 0 else None
        self.deactivate_at = faults["deactivate_at_s"] if faults["deactivate_at_s"] >= 0 else None


def load_config(path):
    return Config(sc.load(path, SCHEMA, cross_checks))


T_START = time.monotonic()


tool_log = sl.get_logger("tool")


def utc_now():
    return dt.datetime.now(dt.timezone.utc)


# ================================================================ tool model
class Chamber:
    def __init__(self, name):
        self.name = name
        self.state = "IDLE"  # IDLE, EXCHANGE, EXECUTING
        self.ept = "IDLE"  # E116 view: IDLE, BUSY, BLOCKED
        self.job_id = self.recipe_id = self.wafer_id = ""
        self.step_index = 0
        self.t_state = time.monotonic()
        self.gas_on = False
        self.flow_setpoint = 0.0
        self.wafers_since_clean = 0

    def elapsed(self):
        return time.monotonic() - self.t_state

    def flow_actual(self):
        if self.flow_setpoint == 0.0:
            return 0.0
        return round(self.flow_setpoint * random.uniform(0.99, 1.01), 1)


class Job:
    def __init__(self, job_id, wafer_count, seq_recipe, chamber_recipe):
        self.job_id = job_id
        self.seq_recipe = seq_recipe  # one stage: any chamber runs the chamber recipe
        self.chamber_recipe = chamber_recipe
        self.wafer_count = wafer_count
        self.state = "QUEUED"  # QUEUED, SETTING_UP, PROCESSING, PROCESS_COMPLETE
        self.started = 0  # wafers handed to a chamber
        self.completed = 0


class Tool:
    """Job queue, scheduler, robot and chambers. Every transition goes through emit()."""

    def __init__(self, args):
        self.args = args
        self.chambers = {name: Chamber(name) for name in args.chambers}
        self.jobs = []  # FIFO; jobs[0] is the running job
        self.control_state = "ONLINE-REMOTE"
        self.listeners = []  # callables(event); the interface adapters
        self.robot = asyncio.Lock()
        self.changed = asyncio.Condition()
        self.job_numbers = itertools.count(1)

    # -- the event bus: one source, every interface adapter sees the same transitions
    def emit(self, name, **context):
        event = dict(name=name, time=utc_now(), **context)
        if name in (
            "JobQueued",
            "JobStarted",
            "JobCompleted",
            "ExecutionStarted",
            "ExecutionCompleted",
            "GasOn",
            "GasOff",
            "ControlStateChanged",
        ):
            detail = " ".join("%s=%s" % (key, value) for key, value in context.items() if value not in ("", None))
            tool_log.info("%-18s %s", name, detail)
        for listener in list(self.listeners):
            listener(event)

    def jitter(self, seconds):
        spread = self.args.jitter
        return seconds * random.uniform(1.0 - spread, 1.0 + spread)

    def set_ept(self, pm, state):
        if pm.ept != state:
            pm.ept = state
            self.emit("ModuleStateChanged", module=pm.name, ept_state=state, blocked_reason="")

    def set_control_state(self, state):
        if state == "OFFLINE":  # report the transition, then go offline
            self.emit("ControlStateChanged", control_state=state)
            self.control_state = state
        else:  # go online, then report
            self.control_state = state
            self.emit("ControlStateChanged", control_state=state)

    # -- tool level: jobs
    async def submit_job(self, wafers):
        job = Job(
            "PJ%d" % next(self.job_numbers),
            wafers,
            self.args.seq_recipe,
            self.args.product_recipe,
        )
        async with self.changed:
            self.jobs.append(job)
            self.changed.notify_all()
        self.emit(
            "JobQueued",
            job_id=job.job_id,
            seq_recipe=job.seq_recipe,
            wafer_count=wafers,
        )

    async def job_loop(self):
        while True:
            async with self.changed:
                await self.changed.wait_for(lambda: bool(self.jobs))
            job = self.jobs[0]
            job.state = "SETTING_UP"
            await asyncio.sleep(self.args.setup_s)
            async with self.changed:
                job.state = "PROCESSING"
                self.changed.notify_all()
            self.emit(
                "JobStarted",
                job_id=job.job_id,
                seq_recipe=job.seq_recipe,
                wafer_count=job.wafer_count,
            )
            async with self.changed:
                await self.changed.wait_for(lambda: job.completed == job.wafer_count)
                job.state = "PROCESS_COMPLETE"
                self.jobs.pop(0)
            self.emit(
                "JobCompleted",
                job_id=job.job_id,
                seq_recipe=job.seq_recipe,
                wafer_count=job.wafer_count,
            )

    def _wafer_waiting(self):
        return (
            bool(self.jobs) and self.jobs[0].state == "PROCESSING" and self.jobs[0].started < self.jobs[0].wafer_count
        )

    # -- chamber level: the scheduler is "first chamber free takes the next wafer"
    async def chamber_loop(self, pm):
        while True:
            self.set_ept(pm, "IDLE")
            async with self.changed:
                await self.changed.wait_for(self._wafer_waiting)
                job = self.jobs[0]
                job.started += 1
                wafer_id = "W%d" % job.started
            await self.robot_move(pm)  # load
            await self.execute(pm, job.chamber_recipe, job.job_id, wafer_id)
            await self.robot_move(pm)  # unload
            pm.wafers_since_clean += 1
            async with self.changed:
                job.completed += 1
                self.changed.notify_all()
            if pm.wafers_since_clean >= self.args.clean_every:  # tool-internal clean
                await self.execute(pm, self.args.clean_recipe, "", "")
                pm.wafers_since_clean = 0

    async def robot_move(self, pm):
        pm.state, pm.t_state = "EXCHANGE", time.monotonic()
        self.set_ept(pm, "BUSY")
        async with self.robot:  # one robot, serialized
            await asyncio.sleep(self.jitter(self.args.exchange_s))
        pm.state, pm.t_state = "IDLE", time.monotonic()

    async def execute(self, pm, recipe_id, job_id, wafer_id):
        pm.state, pm.job_id, pm.recipe_id, pm.wafer_id = (
            "EXECUTING",
            job_id,
            recipe_id,
            wafer_id,
        )
        self.set_ept(pm, "BUSY")
        ctx = dict(module=pm.name, job_id=job_id, recipe_id=recipe_id, wafer_id=wafer_id)
        self.emit("ExecutionStarted", **ctx)
        for index, (_name, seconds, gas) in enumerate(self.args.recipes[recipe_id], start=1):
            pm.step_index, pm.t_state = index, time.monotonic()
            self.emit("StepStarted", **ctx, step_index=index)
            if gas:
                pm.gas_on, pm.flow_setpoint = True, self.args.gas_flow_sccm[recipe_id]
                self.emit("GasOn", **ctx, step_index=index)
            await asyncio.sleep(self.jitter(seconds))
            if gas:
                pm.gas_on, pm.flow_setpoint = False, 0.0
                self.emit("GasOff", **ctx, step_index=index)
            self.emit("StepCompleted", **ctx, step_index=index)
        self.emit("ExecutionCompleted", **ctx)
        pm.state, pm.t_state = "IDLE", time.monotonic()
        pm.job_id = pm.recipe_id = pm.wafer_id = ""
        pm.step_index = 0


# ================================================================ scenario and faults
async def feed_jobs(tool, args):
    await asyncio.sleep(args.first_job)
    for job_number in itertools.count(1):
        await tool.submit_job(args.wafers)
        if args.jobs and job_number >= args.jobs:
            return
        await asyncio.sleep(args.job_every)


async def at(seconds, action):
    await asyncio.sleep(max(0.0, seconds - (time.monotonic() - T_START)))
    result = action()
    if asyncio.iscoroutine(result):
        await result


async def main(args):
    random.seed(args.seed)
    tool = Tool(args)
    tasks = [tool.job_loop(), feed_jobs(tool, args)]
    tasks += [tool.chamber_loop(pm) for pm in tool.chambers.values()]
    tasks.append(eda_server.serve(tool, args, T_START))
    await asyncio.gather(*tasks)


if __name__ == "__main__":
    try:
        cfg = load_config(sc.config_path("config/fab_sim.yaml"))
    except sc.ConfigError as exc:
        sys.exit(str(exc))
    sl.setup(sl.FAB_SIM, cfg.log_level, cfg.log_file)
    try:
        asyncio.run(main(cfg))
    except KeyboardInterrupt:
        tool_log.info("shutting down")
