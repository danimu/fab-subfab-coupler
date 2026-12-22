#!/usr/bin/env python3

import asyncio
import datetime
import itertools
import random
import struct
import sys
import time

import eda_server
import simconfig
import simlog

POSITIVE = simconfig.Num(0.0, lo_open=True)
SCHEMA = {
    "network": {"host": simconfig.Str(), "eda_port": simconfig.Int(1, 65535)},
    "chambers": simconfig.List_(simconfig.Str(), min_len=1),
    "recipes": simconfig.Map(
        {
            "steps": simconfig.List_(
                {"name": simconfig.Str(), "duration_s": POSITIVE, "gas": simconfig.Bool()}, min_len=1
            ),
        },
        min_len=1,
    ),
    "sequence": {
        "seq_recipe": simconfig.Str(),
        "product_recipe": simconfig.Str(),
        "clean_recipe": simconfig.Str(),
        "clean_every_wafers": simconfig.Int(1),
    },
    "timing": {
        "setup_s": simconfig.Num(0.0),
        "exchange_s": simconfig.Num(0.0),
        "jitter": simconfig.Num(0.0, 1.0),
        "seed": simconfig.Int(),
    },
    "workload": {
        "first_job_at_s": simconfig.Num(0.0),
        "job_every_s": POSITIVE,
        "jobs": simconfig.Int(0),
        "wafers_per_job": simconfig.Int(1),
    },
    "interlock": {
        "enabled": simconfig.Bool(),
        "host": simconfig.Str(),
        "port": simconfig.Int(1, 65535),
        "timeout_s": POSITIVE,
    },
    "log": {"level": simconfig.Str(tuple(simlog.LEVELS)), "file": simconfig.Str(allow_empty=True)},
    "faults": {
        "skip_seq_at_s": simconfig.Num(-1.0),
        "deactivate_at_s": simconfig.Num(-1.0),
        "idle_hint_error_s": simconfig.Num(),  # added to the announced idle time: positive = hint too long
        "idle_hint_error_from_s": simconfig.Num(0.0),
        "interlock_cut_at_s": simconfig.Num(-1.0),
    },
}


def cross_checks(document):
    errors = []
    for key in ("product_recipe", "clean_recipe"):
        if document["sequence"][key] not in document["recipes"]:
            errors.append("sequence.%s: unknown recipe %r" % (key, document["sequence"][key]))
    return errors


class Config:
    def __init__(self, document):
        self.host = document["network"]["host"]
        self.eda_port = document["network"]["eda_port"]
        self.chambers = list(document["chambers"])
        # A recipe is a list of steps: (name, nominal seconds, process gas on).
        self.recipes = {
            name: [(step["name"], float(step["duration_s"]), step["gas"]) for step in recipe["steps"]]
            for name, recipe in document["recipes"].items()
        }
        sequence, timing, workload, interlock, faults = (
            document["sequence"],
            document["timing"],
            document["workload"],
            document["interlock"],
            document["faults"],
        )
        self.seq_recipe, self.product_recipe = sequence["seq_recipe"], sequence["product_recipe"]
        self.clean_recipe, self.clean_every_wafers = sequence["clean_recipe"], sequence["clean_every_wafers"]
        self.setup_s, self.exchange_s = float(timing["setup_s"]), float(timing["exchange_s"])
        self.jitter_fraction, self.seed = float(timing["jitter"]), timing["seed"]
        self.first_job_at_s, self.job_every_s = float(workload["first_job_at_s"]), float(workload["job_every_s"])
        self.jobs, self.wafers_per_job = workload["jobs"], workload["wafers_per_job"]
        self.log_level, self.log_file = document["log"]["level"], document["log"]["file"]
        self.skip_seq_at = faults["skip_seq_at_s"] if faults["skip_seq_at_s"] >= 0 else None
        self.deactivate_at = faults["deactivate_at_s"] if faults["deactivate_at_s"] >= 0 else None
        self.idle_hint_error = float(faults["idle_hint_error_s"])
        self.idle_hint_error_from = float(faults["idle_hint_error_from_s"])
        self.interlock_enabled = interlock["enabled"]
        self.interlock_host, self.interlock_port = interlock["host"], interlock["port"]
        self.interlock_timeout_s = float(interlock["timeout_s"])
        self.interlock_cut_at = faults["interlock_cut_at_s"] if faults["interlock_cut_at_s"] >= 0 else None


def load_config(path):
    return Config(simconfig.load(path, SCHEMA, cross_checks))


START_TIME = time.monotonic()

tool_log = simlog.get_logger("tool")


def utc_now():
    return datetime.datetime.now(datetime.timezone.utc)


class Chamber:
    def __init__(self, name):
        self.name = name
        self.state = "IDLE"
        self.ept = "IDLE"  # E116 equipment performance state
        self.job_id = self.recipe_id = self.wafer_id = ""
        self.gas_on = False
        self.wafers_since_clean = 0


class Job:
    def __init__(self, job_id, wafer_count, seq_recipe, chamber_recipe):
        self.job_id = job_id
        self.seq_recipe = seq_recipe  # one stage only: any chamber runs the chamber recipe
        self.chamber_recipe = chamber_recipe
        self.wafer_count = wafer_count
        self.state = "QUEUED"
        self.started = 0  # wafers handed to a chamber
        self.completed = 0


class Tool:
    def __init__(self, tool_config):
        self.config = tool_config
        self.chambers = {name: Chamber(name) for name in tool_config.chambers}
        self.jobs = []  # FIFO; jobs[0] is the running job
        self.listeners = []
        self.robot = asyncio.Lock()
        self.changed = asyncio.Condition()
        self.job_numbers = itertools.count(1)
        self.next_job_at = None  # monotonic time of the next submission; None: none planned
        self.idle_announced = False
        self.interlock = Interlock(tool_config)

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
            "ExpectedIdleAnnounced",
        ):
            detail = " ".join("%s=%s" % (key, value) for key, value in context.items() if value not in ("", None))
            tool_log.info("%-18s %s", name, detail)
        for listener in list(self.listeners):
            listener(event)

    def jittered(self, seconds):
        spread = self.config.jitter_fraction
        return seconds * random.uniform(1.0 - spread, 1.0 + spread)

    def set_ept(self, chamber, state):
        if chamber.ept != state:
            chamber.ept = state
            self.emit("ModuleStateChanged", module=chamber.name, epstate_since=state, blocked_reason="")

    async def submit_job(self, wafer_count):
        job = Job(
            "PJ%d" % next(self.job_numbers),
            wafer_count,
            self.config.seq_recipe,
            self.config.product_recipe,
        )
        self.idle_announced = False
        async with self.changed:
            self.jobs.append(job)
            self.changed.notify_all()
        self.emit(
            "JobQueued",
            job_id=job.job_id,
            seq_recipe=job.seq_recipe,
            wafer_count=wafer_count,
        )

    async def job_loop(self):
        while True:
            async with self.changed:
                await self.changed.wait_for(lambda: bool(self.jobs))
            job = self.jobs[0]
            job.state = "SETTING_UP"
            await asyncio.sleep(self.config.setup_s)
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
            self.maybe_announce_idle()

    def maybe_announce_idle(self):
        # The workload is periodic, so the announced time is exact unless `faults.idle_hint_error_s` says otherwise.
        if self.idle_announced or self.jobs or self.next_job_at is None:
            return
        if any(chamber.state != "IDLE" for chamber in self.chambers.values()):
            return
        self.idle_announced = True
        now = time.monotonic()
        expected = self.next_job_at - now + self.config.setup_s + self.config.exchange_s
        if self.config.idle_hint_error and now - START_TIME >= self.config.idle_hint_error_from:
            expected += self.config.idle_hint_error
        self.emit("ExpectedIdleAnnounced", expected_idle_s=max(0.0, expected))

    def _wafer_waiting(self):
        return (
            bool(self.jobs) and self.jobs[0].state == "PROCESSING" and self.jobs[0].started < self.jobs[0].wafer_count
        )

    # The first free chamber takes the next wafer.
    async def chamber_loop(self, chamber):
        while True:
            self.set_ept(chamber, "IDLE")
            self.maybe_announce_idle()
            async with self.changed:
                await self.changed.wait_for(self._wafer_waiting)
                job = self.jobs[0]
                job.started += 1
                wafer_id = "W%d" % job.started
            await self.robot_move(chamber)
            await self.execute(chamber, job.chamber_recipe, job.job_id, wafer_id)
            await self.robot_move(chamber)
            chamber.wafers_since_clean += 1
            async with self.changed:
                job.completed += 1
                self.changed.notify_all()
            if chamber.wafers_since_clean >= self.config.clean_every_wafers:
                await self.execute(chamber, self.config.clean_recipe, "", "")
                chamber.wafers_since_clean = 0

    async def robot_move(self, chamber):
        chamber.state = "EXCHANGE"
        self.set_ept(chamber, "BUSY")
        async with self.robot:
            await asyncio.sleep(self.jittered(self.config.exchange_s))
        chamber.state = "IDLE"

    async def execute(self, chamber, recipe_id, job_id, wafer_id):
        chamber.state, chamber.job_id, chamber.recipe_id, chamber.wafer_id = (
            "EXECUTING",
            job_id,
            recipe_id,
            wafer_id,
        )
        self.set_ept(chamber, "BUSY")
        event_context = dict(module=chamber.name, job_id=job_id, recipe_id=recipe_id, wafer_id=wafer_id)
        self.emit("ExecutionStarted", **event_context)
        for _name, seconds, gas in self.config.recipes[recipe_id]:
            if gas:
                await self.interlock.wait_permitted(chamber.name)
                chamber.gas_on = True
                self.emit("GasOn", **event_context)
            await asyncio.sleep(self.jittered(seconds))
            if gas:
                chamber.gas_on = False
                self.emit("GasOff", **event_context)
        self.emit("ExecutionCompleted", **event_context)
        chamber.state = "IDLE"
        chamber.job_id = chamber.recipe_id = chamber.wafer_id = ""


class Interlock:
    FRAME = struct.Struct(">IB")
    POLL_S = 0.02

    def __init__(self, interlock_config):
        self.config = interlock_config
        self.ready = False
        self.received_at = 0.0
        self.expected = None

    def permitted(self):
        if not self.config.interlock_enabled:
            return True
        fresh = time.monotonic() - self.received_at <= self.config.interlock_timeout_s
        return self.ready and fresh

    async def wait_permitted(self, chamber):
        if self.permitted():
            return
        started = time.monotonic()
        tool_log.warning("%s gas step waits for the interlock", chamber)
        while not self.permitted():
            await asyncio.sleep(self.POLL_S)
        tool_log.info("%s gas step released after %.1f s", chamber, time.monotonic() - started)

    async def serve(self):
        server = await asyncio.start_server(self.run, self.config.interlock_host, self.config.interlock_port)
        async with server:
            await server.serve_forever()

    async def run(self, reader, writer):
        self.expected = None
        try:
            while True:
                sequence, state = self.FRAME.unpack(await reader.readexactly(self.FRAME.size))
                cut_at = self.config.interlock_cut_at
                if cut_at is not None and time.monotonic() - START_TIME >= cut_at:
                    continue
                if self.expected is not None and sequence != self.expected:
                    tool_log.warning("interlock: expected frame %d, got %d", self.expected, sequence)
                self.expected = (sequence + 1) & 0xFFFFFFFF
                ready = state == 1
                if ready != self.ready:
                    tool_log.info("interlock: unit is %s", "ready" if ready else "not ready")
                self.ready = ready
                self.received_at = time.monotonic()
        except (asyncio.IncompleteReadError, ConnectionError):
            pass
        finally:
            self.ready = False
            writer.close()


async def feed_jobs(tool, config):
    tool.next_job_at = time.monotonic() + config.first_job_at_s
    await asyncio.sleep(config.first_job_at_s)
    for job_number in itertools.count(1):
        tool.next_job_at = None
        await tool.submit_job(config.wafers_per_job)
        if config.jobs and job_number >= config.jobs:
            return
        tool.next_job_at = time.monotonic() + config.job_every_s
        await asyncio.sleep(config.job_every_s)


async def at(seconds, action):
    await asyncio.sleep(max(0.0, seconds - (time.monotonic() - START_TIME)))
    result = action()
    if asyncio.iscoroutine(result):
        await result


async def main(fab_config):
    random.seed(fab_config.seed)

    tool = Tool(fab_config)
    tasks = [tool.job_loop(), feed_jobs(tool, fab_config)]
    tasks += [tool.chamber_loop(chamber) for chamber in tool.chambers.values()]
    tasks.append(eda_server.serve(tool, fab_config, START_TIME))
    if fab_config.interlock_enabled:
        tasks.append(tool.interlock.serve())

    await asyncio.gather(*tasks)


if __name__ == "__main__":
    try:
        config = load_config(simconfig.config_path("config/fab_sim.yaml"))
    except simconfig.ConfigError as config_error:
        sys.exit(str(config_error))
    simlog.setup(simlog.FAB_SIM, config.log_level, config.log_file)
    try:
        asyncio.run(main(config))
    except KeyboardInterrupt:
        tool_log.info("shutting down")
