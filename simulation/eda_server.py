"""
eda_server.py - EDA-like gRPC interface of fab_sim (Freeze 2 model, gRPC transport).

Needs:  grpcio and protobuf (requirements.txt) and the generated stubs in simulation/.proto-gen/,
        which scripts/generate_proto_py.sh creates from proto/fab_eda.proto.
Imported by fab_sim.py; runs in the same asyncio loop as the tool model (grpc.aio).
"""

import asyncio
import itertools
import sys
import time
from pathlib import Path

import grpc
from google.protobuf.timestamp_pb2 import Timestamp

# the generated stubs are not tracked by git: look for them next to this file
sys.path.insert(0, str(Path(__file__).resolve().parent / ".proto-gen"))

import simlog as sl  # noqa: E402
import fab_eda_pb2 as pb  # noqa: E402
import fab_eda_pb2_grpc as rpc  # noqa: E402

# ---------------------------------------------------------------- equipment model (E120 + E125)
# Parameter name -> (type, unit, key in a tool event). Types: string, uint, real, bool, list.
PM_PARAMETERS = {
    "JobId": ("string", "", "job_id"),
    "RecipeId": ("string", "", "recipe_id"),
    "WaferId": ("string", "", "wafer_id"),
    "StepIndex": ("uint", "", "step_index"),
    "FailReason": ("string", "", "fail_reason"),
    "EptState": ("string", "", "ept_state"),
    "BlockedReason": ("string", "", "blocked_reason"),
    "State": ("string", "", None),
    "StateElapsedS": ("real", "s", None),
    "GasOn": ("bool", "", None),
    "WafersSinceClean": ("uint", "", None),
}
PM_EVENTS = {
    "ExecutionStarted": ["JobId", "RecipeId", "WaferId"],
    "StepStarted": ["JobId", "RecipeId", "WaferId", "StepIndex"],
    "StepCompleted": ["JobId", "RecipeId", "WaferId", "StepIndex"],
    "ExecutionCompleted": ["JobId", "RecipeId", "WaferId"],
    "ExecutionFailed": ["JobId", "RecipeId", "WaferId", "StepIndex", "FailReason"],
    "ModuleStateChanged": ["EptState", "BlockedReason"],
    "GasOn": ["RecipeId", "StepIndex"],
    "GasOff": ["RecipeId", "StepIndex"],
}
MFC_PARAMETERS = {
    "FlowActual": ("real", "sccm", None),
    "FlowSetpoint": ("real", "sccm", None),
}
JOB_PARAMETERS = {
    "JobId": ("string", "", "job_id"),
    "SeqRecipe": ("string", "", "seq_recipe"),
    "WaferCount": ("uint", "", "wafer_count"),
    "JobQueue": ("list", "", None),
}
JOB_EVENTS = {
    name: ["JobId", "SeqRecipe", "WaferCount"] for name in ("JobQueued", "JobStarted", "JobCompleted", "JobAborted")
}

log_eda = sl.get_logger("eda")
log_fault = sl.get_logger("fault")

NODES = {  # path -> (E120 type, parameters, events, state machines)
    "Tool": ("Equipment", {}, {}, ["E30"]),
    "Tool/JobManager": ("Subsystem", JOB_PARAMETERS, JOB_EVENTS, ["E40"]),
}  # the chamber nodes are added from the config by register_chambers()


def register_chambers(names):
    for name in names:
        NODES["Tool/%s" % name] = ("Module", PM_PARAMETERS, PM_EVENTS, ["E157", "E116"])
        NODES["Tool/%s/MFC1" % name] = ("IODevice", MFC_PARAMETERS, {}, [])


def timestamp(moment=None):
    result = Timestamp()
    if moment is None:
        result.GetCurrentTime()
    else:
        result.FromDatetime(moment)
    return result


def to_value(kind, raw):
    if kind == "string":
        return pb.Value(text=str(raw))
    if kind == "uint":
        return pb.Value(uint=int(raw))
    if kind == "real":
        return pb.Value(real=float(raw))
    if kind == "bool":
        return pb.Value(flag=bool(raw))
    return pb.Value(
        list=pb.ValueList(
            items=[
                (
                    to_value("list", item)
                    if isinstance(item, list)
                    else to_value("uint" if isinstance(item, int) else "string", item)
                )
                for item in raw
            ]
        )
    )


def event_source(event):
    if "module" in event:
        return "Tool/" + event["module"]
    if event["name"].startswith("Job"):
        return "Tool/JobManager"
    return "Tool"


def current_value(tool, source, name):
    """Current value of a parameter; None if it does not exist."""
    parts = source.split("/")
    if source == "Tool/JobManager":
        if name == "JobQueue":
            return [[job.job_id, job.seq_recipe, job.wafer_count - job.started] for job in tool.jobs]
        return None  # job DVs exist only inside their events
    if len(parts) >= 2 and parts[1] in tool.chambers:
        pm = tool.chambers[parts[1]]
        if len(parts) == 3:  # Tool/PMx/MFC1
            return {
                "FlowActual": pm.flow_actual(),
                "FlowSetpoint": pm.flow_setpoint,
            }.get(name)
        return {
            "JobId": pm.job_id,
            "RecipeId": pm.recipe_id,
            "WaferId": pm.wafer_id,
            "StepIndex": pm.step_index,
            "FailReason": "",
            "EptState": pm.ept,
            "BlockedReason": "",
            "State": pm.state,
            "StateElapsedS": pm.elapsed(),
            "GasOn": pm.gas_on,
            "WafersSinceClean": pm.wafers_since_clean,
        }.get(name)
    return None


def parameter_value(tool, source, name, event=None):
    kind, _unit, key = NODES[source][1][name]
    if event is not None and key is not None and key in event:
        return to_value(kind, event[key])  # value at the time of the event
    return to_value(kind, current_value(tool, source, name))


# ---------------------------------------------------------------- sessions and plans
class Session:
    def __init__(self, session_id, client_id):
        self.id, self.client_id = session_id, client_id
        self.plans = {}  # plan ID -> pb.DataCollectionPlan
        self.active = set()  # active plan IDs
        self.queue = None  # asyncio.Queue of the open Subscribe stream, if any
        self.seq = 0
        self.traces = {}  # (plan ID, request ID) -> sampling task


class Eda:
    def __init__(self, tool, args):
        self.tool, self.args = tool, args
        self.sessions = {}
        self.numbers = itertools.count(1)
        self.drop_next = False  # fault: lose the next report
        tool.listeners.append(self.on_tool_event)

    def session(self, session_id, context):
        session = self.sessions.get(session_id)
        if session is None:
            context.set_code(grpc.StatusCode.UNAUTHENTICATED)
            context.set_details("unknown session")
        return session

    def push(self, session, plan_id, event_reports=(), trace_reports=()):
        session.seq += 1
        if self.drop_next:
            self.drop_next = False
            log_fault.warning("EDA report seq=%d dropped", session.seq)
            return
        if session.queue is None:
            return  # no consumer connected: the report is lost (seq shows it)
        data = pb.NewData(
            plan_id=plan_id,
            report_time=timestamp(),
            seq=session.seq,
            event_reports=list(event_reports),
            trace_reports=list(trace_reports),
        )
        session.queue.put_nowait(pb.ConsumerMessage(new_data=data))

    def on_tool_event(self, event):
        source = event_source(event)
        for session in list(self.sessions.values()):
            for plan_id in list(session.active):
                plan = session.plans[plan_id]
                for req in plan.event_requests:
                    if req.source == source and req.event == event["name"]:
                        values = [parameter_value(self.tool, source, name, event) for name in req.parameters]
                        report = pb.EventReport(
                            request_id=req.id,
                            source=source,
                            event=event["name"],
                            values=values,
                        )
                        self.push(session, plan_id, event_reports=[report])
                for trace in plan.trace_requests:
                    key = (plan_id, trace.id)
                    if trace.start.source == source and trace.start.event == event["name"]:
                        if key not in session.traces:
                            session.traces[key] = asyncio.ensure_future(self.sample(session, plan_id, trace))
                    elif trace.stop.source == source and trace.stop.event == event["name"]:
                        task = session.traces.pop(key, None)
                        if task:
                            task.cancel()

    async def sample(self, session, plan_id, trace):
        while True:
            values = [parameter_value(self.tool, ref.source, ref.name) for ref in trace.parameters]
            sample = pb.TraceSample(collection_time=timestamp(), values=values)
            self.push(
                session,
                plan_id,
                trace_reports=[pb.TraceReport(request_id=trace.id, samples=[sample])],
            )
            await asyncio.sleep(trace.interval_s)

    def stop_traces(self, session, plan_id=None):
        for trace_key in [key for key in session.traces if plan_id in (None, key[0])]:
            session.traces.pop(trace_key).cancel()

    def validate(self, plan):
        errors = []
        for req in plan.event_requests:
            node = NODES.get(req.source)
            if node is None:
                errors.append(pb.RequestError(request_id=req.id, reason="unknown source " + req.source))
            elif req.event not in node[2]:
                errors.append(pb.RequestError(request_id=req.id, reason="unknown event " + req.event))
            elif any(name not in node[1] for name in req.parameters):
                errors.append(pb.RequestError(request_id=req.id, reason="unknown parameter"))
        for trace in plan.trace_requests:
            if trace.interval_s < 0.1:
                errors.append(pb.RequestError(request_id=trace.id, reason="interval below 0.1 s"))
            if any(ref.source not in NODES or ref.name not in NODES[ref.source][1] for ref in trace.parameters):
                errors.append(pb.RequestError(request_id=trace.id, reason="unknown parameter"))
        return errors


# ---------------------------------------------------------------- gRPC services
class SessionManager(rpc.SessionManagerServicer):
    def __init__(self, eda):
        self.eda = eda

    async def EstablishSession(self, request, context):
        sid = "S%d" % next(self.eda.numbers)
        self.eda.sessions[sid] = Session(sid, request.client_id)
        log_eda.info("EstablishSession client=%s -> session %s", request.client_id, sid)
        return pb.EstablishSessionResponse(session_id=sid)

    async def SessionPing(self, request, context):
        if self.eda.session(request.session_id, context) is None:
            return pb.SessionPingResponse()
        return pb.SessionPingResponse(equipment_time=timestamp())

    async def CloseSession(self, request, context):
        session = self.eda.sessions.pop(request.session_id, None)
        if session:
            self.eda.stop_traces(session)
            log_eda.info("CloseSession %s", session.id)
        return pb.CloseSessionResponse()


class Metadata(rpc.EquipmentMetadataManagerServicer):
    def __init__(self, eda):
        self.eda = eda

    async def GetEquipmentStructure(self, request, context):
        if self.eda.session(request.session_id, context) is None:
            return pb.GetEquipmentStructureResponse()

        def build(path):
            children = [build(child) for child in NODES if child.rsplit("/", 1)[0] == path and child != path]
            return pb.EquipmentNode(name=path.split("/")[-1], type=NODES[path][0], children=children)

        return pb.GetEquipmentStructureResponse(root=build("Tool"))

    async def GetEquipmentNodeDescriptions(self, request, context):
        if self.eda.session(request.session_id, context) is None:
            return pb.GetEquipmentNodeDescriptionsResponse()
        nodes = []
        for path in request.node_paths:
            if path not in NODES:
                continue
            _type, params, events, machines = NODES[path]
            nodes.append(
                pb.NodeDescription(
                    path=path,
                    state_machines=machines,
                    parameters=[
                        pb.ParameterDescription(name=name, type=kind, unit=unit)
                        for name, (kind, unit, _key) in params.items()
                    ],
                    events=[pb.EventDescription(name=name, data_parameters=data) for name, data in events.items()],
                )
            )
        return pb.GetEquipmentNodeDescriptionsResponse(nodes=nodes)


class DataCollection(rpc.DataCollectionManagerServicer):
    def __init__(self, eda):
        self.eda = eda

    async def DefinePlan(self, request, context):
        session = self.eda.session(request.session_id, context)
        if session is None:
            return pb.DefinePlanResponse()
        if request.plan.id in session.plans:
            return pb.DefinePlanResponse(errors=[pb.RequestError(reason="plan ID already defined")])
        errors = self.eda.validate(request.plan)
        if not errors:
            session.plans[request.plan.id] = request.plan
        log_eda.info(
            "DefinePlan %s: %d event and %d trace requests -> %s",
            request.plan.id,
            len(request.plan.event_requests),
            len(request.plan.trace_requests),
            "accepted" if not errors else "rejected",
        )
        return pb.DefinePlanResponse(accepted=not errors, errors=errors)

    async def ActivatePlan(self, request, context):
        session = self.eda.session(request.session_id, context)
        if session is None or request.plan_id not in session.plans:
            return pb.PlanResponse(ok=False, error="unknown plan")
        session.active.add(request.plan_id)
        return pb.PlanResponse(ok=True)

    async def DeactivatePlan(self, request, context):
        session = self.eda.session(request.session_id, context)
        if session is None:
            return pb.PlanResponse(ok=False, error="unknown session")
        session.active.discard(request.plan_id)
        self.eda.stop_traces(session, request.plan_id)
        return pb.PlanResponse(ok=True)

    async def DeletePlan(self, request, context):
        session = self.eda.session(request.session_id, context)
        if session is None:
            return pb.PlanResponse(ok=False, error="unknown session")
        session.active.discard(request.plan_id)
        self.eda.stop_traces(session, request.plan_id)
        session.plans.pop(request.plan_id, None)
        return pb.PlanResponse(ok=True)

    async def GetActivePlanIds(self, request, context):
        session = self.eda.session(request.session_id, context)
        return pb.GetActivePlanIdsResponse(plan_ids=sorted(session.active) if session else [])

    async def GetParameterValues(self, request, context):
        if self.eda.session(request.session_id, context) is None:
            return pb.GetParameterValuesResponse()
        values = []
        for ref in request.parameters:
            node = NODES.get(ref.source)
            ok = (
                node is not None
                and ref.name in node[1]
                and current_value(self.eda.tool, ref.source, ref.name) is not None
            )
            values.append(
                pb.ParameterValue(
                    parameter=ref,
                    valid=ok,
                    value=(parameter_value(self.eda.tool, ref.source, ref.name) if ok else pb.Value()),
                )
            )
        return pb.GetParameterValuesResponse(time=timestamp(), values=values)

    async def GetCurrentDateTime(self, request, context):
        return pb.GetCurrentDateTimeResponse(time=timestamp())


class Consumer(rpc.DcpConsumerServicer):
    def __init__(self, eda):
        self.eda = eda

    async def Subscribe(self, request, context):
        session = self.eda.session(request.session_id, context)
        if session is None:
            return
        queue = asyncio.Queue()
        session.queue = queue  # a new stream replaces an old one
        log_eda.info("Subscribe: report stream open for session %s", session.id)
        loop = asyncio.get_running_loop()
        next_ping = loop.time()
        try:
            while True:
                try:
                    msg = await asyncio.wait_for(queue.get(), max(0.0, next_ping - loop.time()))
                except asyncio.TimeoutError:
                    msg = pb.ConsumerMessage(ping=pb.StreamPing(time=timestamp()))
                    next_ping += 1.0  # SessionPing on the stream every 1 s
                yield msg
        finally:
            if session.queue is queue:
                session.queue = None
            log_eda.info("report stream of session %s closed", session.id)


async def fault_skip_seq(eda, at_s, t_start):
    await asyncio.sleep(at_s - (time.monotonic() - t_start))
    log_fault.warning("EDA: the next report will be lost")
    eda.drop_next = True


async def fault_deactivate(eda, at_s, t_start):
    await asyncio.sleep(at_s - (time.monotonic() - t_start))
    for session in eda.sessions.values():
        for plan_id in list(session.active):
            session.active.discard(plan_id)
            eda.stop_traces(session, plan_id)
            log_fault.warning("EDA: plan %s of session %s deactivated", plan_id, session.id)
            if session.queue:
                session.queue.put_nowait(
                    pb.ConsumerMessage(dcp_deactivation=pb.DcpDeactivation(plan_id=plan_id, reason="injected"))
                )


async def serve(tool, args, t_start):
    register_chambers(args.chambers)
    eda = Eda(tool, args)
    server = grpc.aio.server()
    rpc.add_SessionManagerServicer_to_server(SessionManager(eda), server)
    rpc.add_EquipmentMetadataManagerServicer_to_server(Metadata(eda), server)
    rpc.add_DataCollectionManagerServicer_to_server(DataCollection(eda), server)
    rpc.add_DcpConsumerServicer_to_server(Consumer(eda), server)
    server.add_insecure_port("%s:%d" % (args.host, args.eda_port))
    await server.start()
    log_eda.info("gRPC server listening on %s:%d", args.host, args.eda_port)
    faults = []
    if args.skip_seq_at is not None:
        faults.append(fault_skip_seq(eda, args.skip_seq_at, t_start))
    if args.deactivate_at is not None:
        faults.append(fault_deactivate(eda, args.deactivate_at, t_start))
    await asyncio.gather(server.wait_for_termination(), *faults)
