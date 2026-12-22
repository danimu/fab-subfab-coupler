"""Logging for the simulators in the coupler's line format (scripts/plot_run.py parses it):

Mon DD HH:MM:SS.uuuuuu Component     : LEVEL  : subcomponent: text key=value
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

_ROOT_LOGGER_NAME = "lab"


class _Formatter(logging.Formatter):
    def __init__(self, component: str) -> None:
        super().__init__()
        self.component = component

    def format(self, record: logging.LogRecord) -> str:
        event_time: float = getattr(record, "event_time", record.created)
        whole_seconds: int = int(event_time)
        stamp: str = time.strftime("%b %e %H:%M:%S", time.localtime(whole_seconds))
        level: str = _LEVEL_NAMES.get(record.levelno, record.levelname[:7].ljust(7))
        subcomponent: str = (
            record.name[len(_ROOT_LOGGER_NAME) + 1 :]
            if record.name.startswith(_ROOT_LOGGER_NAME + ".")
            else record.name
        )
        text: str = record.getMessage().replace("\n", " ")  # one line per message keeps the file greppable
        line: str = "%s.%06d %-10s: %s: %-10s: %s" % (
            stamp,
            int((event_time - whole_seconds) * 1e6),
            self.component,
            level,
            subcomponent,
            text,
        )
        for key, value in getattr(record, "fields", {}).items():
            line += " %s=%s" % (key, value)
        if record.exc_info:
            line += " | " + self.formatException(record.exc_info).replace("\n", " | ")
        return line


def setup(component: str, level: str, log_file: str) -> None:
    if component not in COMPONENTS:
        raise ValueError("unknown log component %r" % component)
    root_logger: logging.Logger = logging.getLogger(_ROOT_LOGGER_NAME)
    root_logger.handlers.clear()
    root_logger.setLevel(LEVELS[level])
    root_logger.propagate = False
    formatter = _Formatter(component)
    if log_file:
        handler: logging.Handler = logging.FileHandler(log_file, mode="a")  # appends, like the coupler
    else:
        handler = logging.StreamHandler(sys.stdout)
    handler.setFormatter(formatter)
    root_logger.addHandler(handler)
    if not log_file:  # errors also go to stderr, as in the coupler's console backend
        stderr_handler = logging.StreamHandler(sys.stderr)
        stderr_handler.setLevel(logging.ERROR)
        stderr_handler.setFormatter(formatter)
        handler.addFilter(lambda record: record.levelno < logging.ERROR)
        root_logger.addHandler(stderr_handler)


def get_logger(subcomponent: str) -> logging.Logger:
    return logging.getLogger("%s.%s" % (_ROOT_LOGGER_NAME, subcomponent))


def at(wall_time: float, **values: Any) -> Dict[str, Any]:
    extra: Dict[str, Any] = {"event_time": wall_time}
    if values:
        extra["fields"] = values
    return extra


def wall_from_monotonic(monotonic_s: float) -> float:
    return time.time() - time.monotonic() + monotonic_s
