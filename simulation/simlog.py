"""
simlog.py - logging for the simulators, in the same line format as the C++ coupler.

    Mon DD HH:MM:SS.uuuuuu Component     : LEVEL  : subcomponent: text key=value

Component names the process and is one of COMPONENTS; the subcomponent is the object or function the
line comes from (the Python logger's name). Built on the standard `logging` module:

    simlog.setup(simlog.SUBFAB_SIM, "info", "")     # once, in main(), after the config is loaded
    log = simlog.get_logger("unit")             # per module or object
    log.info("state -> FULL", extra=simlog.fields(t="3.000"))
    log.info("...", extra=simlog.at(wall_time))  # stamp the line with an event time, not the print time
"""

import logging
import sys
import time
from typing import Any, Dict

FAB_SIM = "FabSim"
SUBFAB_SIM = "SubfabSim"
COMPONENTS = ("Coupler", FAB_SIM, SUBFAB_SIM, "TestRunner")

LEVELS = {"error": logging.ERROR, "warning": logging.WARNING, "info": logging.INFO, "debug": logging.DEBUG}
_LEVEL_NAMES = {logging.ERROR: "ERROR  ", logging.WARNING: "WARNING", logging.INFO: "INFO   ", logging.DEBUG: "DEBUG  "}

_ROOT = "looplab"


class _Formatter(logging.Formatter):
    def __init__(self, component: str) -> None:
        super().__init__()
        self.component = component

    def format(self, record: logging.LogRecord) -> str:
        when: float = getattr(record, "event_time", record.created)
        whole: int = int(when)
        stamp: str = time.strftime("%b %e %H:%M:%S", time.localtime(whole))
        level: str = _LEVEL_NAMES.get(record.levelno, record.levelname[:7].ljust(7))
        sub: str = record.name[len(_ROOT) + 1 :] if record.name.startswith(_ROOT + ".") else record.name
        text: str = record.getMessage().replace("\n", " ")  # one line per message keeps the file greppable
        line: str = "%s.%06d %-10s: %s: %-10s: %s" % (
            stamp,
            int((when - whole) * 1e6),
            self.component,
            level,
            sub,
            text,
        )
        for key, value in getattr(record, "fields", {}).items():
            line += " %s=%s" % (key, value)
        if record.exc_info:
            line += " | " + self.formatException(record.exc_info).replace("\n", " | ")
        return line


def setup(component: str, level: str, file: str) -> None:
    """Configures the process's logging: the console (stderr for errors, like the coupler) and optionally a file."""
    if component not in COMPONENTS:
        raise ValueError("unknown log component %r" % component)
    root: logging.Logger = logging.getLogger(_ROOT)
    root.handlers.clear()
    root.setLevel(LEVELS[level])
    root.propagate = False
    formatter = _Formatter(component)
    if file:
        handler: logging.Handler = logging.FileHandler(file, mode="a")  # appends, like the coupler
    else:
        handler = logging.StreamHandler(sys.stdout)
    handler.setFormatter(formatter)
    root.addHandler(handler)
    if not file:  # errors also go to stderr, as in the coupler's console backend
        err = logging.StreamHandler(sys.stderr)
        err.setLevel(logging.ERROR)
        err.setFormatter(formatter)
        handler.addFilter(lambda record: record.levelno < logging.ERROR)
        root.addHandler(err)


def get_logger(subcomponent: str) -> logging.Logger:
    return logging.getLogger("%s.%s" % (_ROOT, subcomponent))


def fields(**values: Any) -> Dict[str, Any]:
    """`extra=` for key=value fields at the end of the line."""
    return {"fields": values}


def at(wall_time: float, **values: Any) -> Dict[str, Any]:
    """`extra=` that stamps the line with `wall_time` (epoch seconds), optionally with key=value fields."""
    extra: Dict[str, Any] = {"event_time": wall_time}
    if values:
        extra["fields"] = values
    return extra


def wall_from_monotonic(monotonic_s: float) -> float:
    """Converts a time.monotonic() value to epoch seconds."""
    return time.time() - time.monotonic() + monotonic_s
