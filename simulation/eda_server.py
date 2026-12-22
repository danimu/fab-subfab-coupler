import asyncio
import itertools
import sys
import time
from pathlib import Path

import grpc
from google.protobuf.timestamp_pb2 import Timestamp

# The generated stubs are not tracked by git.
sys.path.insert(0, str(Path(__file__).resolve().parent / ".proto-gen"))

import simlog  # noqa: E402
import fab_eda_pb2 as messages  # noqa: E402
import fab_eda_pb2_grpc as services  # noqa: E402

# Parameter name -> (type, unit, key in a tool event).
PM_PARAMETERS = {
    "JobId": ("string", "", "job_id"),
    "RecipeId": ("string", "", "recipe_id"),
    "WaferId": ("string", "", "wafer_id"),
    "FailReason": ("string", "", "fail_reason"),
    "EptState": ("string", "", "ept_state"),
    "BlockedReason": ("string", "", "blocked_reason"),
    "State": ("string", "", None),
    "GasOn": ("bool", "", None),
}
PM_EVENTS = {
    "ExecutionStarted": ["JobId", "RecipeId", "WaferId"],
    "ExecutionCompleted": ["JobId", "RecipeId", "WaferId"],
    "ExecutionFailed": ["JobId", "RecipeId", "WaferId", "FailReason"],
    "ModuleStateChanged": ["EptState", "BlockedReason"],
    "GasOn": ["RecipeId"],
    "GasOff": ["RecipeId"],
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

# Vendor-specific, modeled on SEMI E167; no standard maps E167 into EDA.
TOOL_PARAMETERS = {"ExpectedIdleTimeS": ("real", "s", "expected_idle_s")}
TOOL_EVENTS = {"ExpectedIdleAnnounced": ["ExpectedIdleTimeS"]}

log_eda = simlog.get_logger("eda")
log_fault = simlog.get_logger("fault")

# Path -> (parameters, events); `register_chambers()` adds the chamber nodes.
NODES = {
    "Tool": (TOOL_PARAMETERS, TOOL_EVENTS),
    "Tool/JobManager": (JOB_PARAMETERS, JOB_EVENTS),
}


def register_chambers(chamber_names):
    for name in chamber_names:
        NODES["Tool/%s" % name] = (PM_PARAMETERS, PM_EVENTS)


def timestamp(moment=None):
    result = Timestamp()
    if moment is None:
        result.GetCurrentTime()
    else:
        result.FromDatetime(moment)
    return result


def to_value(kind, raw):
    if kind == "string":
        return messages.Value(text=str(raw))
    if kind == "uint":
        return messages.Value(uint=int(raw))
    if kind == "real":
        return messages.Value(real=float(raw))
    if kind == "bool":
        return messages.Value(flag=bool(raw))
    return messages.Value(
        list=messages.ValueList(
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
    path_parts = source.split("/")
    if source == "Tool/JobManager":
        if name == "JobQueue":
            return [[job.job_id, job.seq_recipe, job.wafer_count - job.started] for job in tool.jobs]
        return None  # job parameters exist only inside their events
    if len(path_parts) == 2 and path_parts[1] in tool.chambers:
        chamber = tool.chambers[path_parts[1]]
        return {
            "JobId": chamber.job_id,
            "RecipeId": chamber.recipe_id,
            "WaferId": chamber.wafer_id,
            "FailReason": "",
            "EptState": chamber.ept,
            "BlockedReason": "",
            "State": chamber.state,
            "GasOn": chamber.gas_on,
        }.get(name)
    return None


def parameter_value(tool, source, name, event=None):
    kind, _unit, key = NODES[source][0][name]
    if event is not None and key is not None and key in event:
        return to_value(kind, event[key])
    return to_value(kind, current_value(tool, source, name))


class Session:
    def __init__(self, session_id, client_id):
        self.id, self.client_id = session_id, client_id
        self.plans = {}
        self.active_plan_ids = set()
        self.report_queue = None  # of the open Subscribe stream, if any
        self.sequence_number = 0


class Eda:
    def __init__(self, tool):
        self.tool = tool
        self.sessions = {}
        self.session_numbers = itertools.count(1)
        self.drop_next_report = False
        tool.listeners.append(self.on_tool_event)

    def session(self, session_id, context):
        session = self.sessions.get(session_id)
        if session is None:
            context.set_code(grpc.StatusCode.UNAUTHENTICATED)
            context.set_details("unknown session")
        return session

    def push(self, session, plan_id, event_reports):
        session.sequence_number += 1
        if self.drop_next_report:
            self.drop_next_report = False
            log_fault.warning("EDA report seq=%d dropped", session.sequence_number)
            return
        if session.report_queue is None:
            return  # no consumer connected: the report is lost, the sequence number shows it
        data = messages.NewData(
            plan_id=plan_id,
            report_time=timestamp(),
            seq=session.sequence_number,
            event_reports=list(event_reports),
        )
        session.report_queue.put_nowait(messages.ConsumerMessage(new_data=data))

    def on_tool_event(self, event):
        source = event_source(event)
        for session in list(self.sessions.values()):
            for plan_id in list(session.active_plan_ids):
                plan = session.plans[plan_id]
                for event_request in plan.event_requests:
                    if event_request.source == source and event_request.event == event["name"]:
                        values = [parameter_value(self.tool, source, name, event) for name in event_request.parameters]
                        report = messages.EventReport(
                            request_id=event_request.id,
                            source=source,
                            event=event["name"],
                            values=values,
                        )
                        self.push(session, plan_id, [report])

    def validate(self, plan):
        errors = []
        for event_request in plan.event_requests:
            node = NODES.get(event_request.source)
            if node is None:
                errors.append(
                    messages.RequestError(request_id=event_request.id, reason="unknown source " + event_request.source)
                )
            elif event_request.event not in node[1]:
                errors.append(
                    messages.RequestError(request_id=event_request.id, reason="unknown event " + event_request.event)
                )
            elif any(name not in node[0] for name in event_request.parameters):
                errors.append(messages.RequestError(request_id=event_request.id, reason="unknown parameter"))
        return errors


class SessionManager(services.SessionManagerServicer):
    def __init__(self, eda):
        self.eda = eda

    async def EstablishSession(self, request, context):
        self.eda.sessions = {
            session_id: session
            for session_id, session in self.eda.sessions.items()
            if session.client_id != request.client_id
        }
        new_session_id = "S%d" % next(self.eda.session_numbers)
        self.eda.sessions[new_session_id] = Session(new_session_id, request.client_id)
        log_eda.info("EstablishSession client=%s -> session %s", request.client_id, new_session_id)
        return messages.EstablishSessionResponse(session_id=new_session_id)


class DataCollection(services.DataCollectionManagerServicer):
    def __init__(self, eda):
        self.eda = eda

    async def DefinePlan(self, request, context):
        session = self.eda.session(request.session_id, context)
        if session is None:
            return messages.DefinePlanResponse()
        if request.plan.id in session.plans:
            return messages.DefinePlanResponse(errors=[messages.RequestError(reason="plan ID already defined")])
        errors = self.eda.validate(request.plan)
        if not errors:
            session.plans[request.plan.id] = request.plan
        log_eda.info(
            "DefinePlan %s: %d event requests -> %s",
            request.plan.id,
            len(request.plan.event_requests),
            "accepted" if not errors else "rejected",
        )
        return messages.DefinePlanResponse(accepted=not errors, errors=errors)

    async def ActivatePlan(self, request, context):
        session = self.eda.session(request.session_id, context)
        if session is None or request.plan_id not in session.plans:
            return messages.PlanResponse(ok=False, error="unknown plan")
        session.active_plan_ids.add(request.plan_id)
        return messages.PlanResponse(ok=True)

    async def DeletePlan(self, request, context):
        session = self.eda.session(request.session_id, context)
        if session is None:
            return messages.PlanResponse(ok=False, error="unknown session")
        session.active_plan_ids.discard(request.plan_id)
        session.plans.pop(request.plan_id, None)
        return messages.PlanResponse(ok=True)

    async def GetParameterValues(self, request, context):
        if self.eda.session(request.session_id, context) is None:
            return messages.GetParameterValuesResponse()
        values = []
        for parameter_ref in request.parameters:
            node = NODES.get(parameter_ref.source)
            is_valid = (
                node is not None
                and parameter_ref.name in node[0]
                and current_value(self.eda.tool, parameter_ref.source, parameter_ref.name) is not None
            )
            values.append(
                messages.ParameterValue(
                    parameter=parameter_ref,
                    valid=is_valid,
                    value=(
                        parameter_value(self.eda.tool, parameter_ref.source, parameter_ref.name)
                        if is_valid
                        else messages.Value()
                    ),
                )
            )
        return messages.GetParameterValuesResponse(time=timestamp(), values=values)


class Consumer(services.DcpConsumerServicer):
    def __init__(self, eda):
        self.eda = eda

    async def Subscribe(self, request, context):
        session = self.eda.session(request.session_id, context)
        if session is None:
            return
        report_queue = asyncio.Queue()
        session.report_queue = report_queue  # a new stream replaces an old one
        log_eda.info("Subscribe: report stream open for session %s", session.id)
        event_loop = asyncio.get_running_loop()
        next_ping = event_loop.time()
        try:
            while True:
                try:
                    message = await asyncio.wait_for(report_queue.get(), max(0.0, next_ping - event_loop.time()))
                except asyncio.TimeoutError:
                    message = messages.ConsumerMessage(ping=messages.StreamPing(time=timestamp()))
                    next_ping += 1.0
                yield message
        finally:
            if session.report_queue is report_queue:
                session.report_queue = None
            log_eda.info("report stream of session %s closed", session.id)


async def fault_skip_seq(eda, at_seconds, start_time):
    await asyncio.sleep(at_seconds - (time.monotonic() - start_time))
    log_fault.warning("EDA: the next report will be lost")
    eda.drop_next_report = True


async def fault_deactivate(eda, at_seconds, start_time):
    await asyncio.sleep(at_seconds - (time.monotonic() - start_time))
    for session in eda.sessions.values():
        for plan_id in list(session.active_plan_ids):
            session.active_plan_ids.discard(plan_id)
            log_fault.warning("EDA: plan %s of session %s deactivated", plan_id, session.id)
            if session.report_queue:
                session.report_queue.put_nowait(
                    messages.ConsumerMessage(
                        dcp_deactivation=messages.DcpDeactivation(plan_id=plan_id, reason="injected")
                    )
                )


async def serve(tool, config, start_time):
    register_chambers(config.chambers)
    eda = Eda(tool)
    server = grpc.aio.server()
    services.add_SessionManagerServicer_to_server(SessionManager(eda), server)
    services.add_DataCollectionManagerServicer_to_server(DataCollection(eda), server)
    services.add_DcpConsumerServicer_to_server(Consumer(eda), server)
    server.add_insecure_port("%s:%d" % (config.host, config.eda_port))
    await server.start()
    log_eda.info("gRPC server listening on %s:%d", config.host, config.eda_port)
    faults = []
    if config.skip_seq_at is not None:
        faults.append(fault_skip_seq(eda, config.skip_seq_at, start_time))
    if config.deactivate_at is not None:
        faults.append(fault_deactivate(eda, config.deactivate_at, start_time))
    await asyncio.gather(server.wait_for_termination(), *faults)
