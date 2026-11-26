"""
simconfig.py - YAML loading and path-reporting validation shared by fab.py and subfab.py.

A schema is plain data:
    Num(lo, hi)  Int(lo, hi)  Bool()  Str(choices)  List(item)  Map(value)  {"key": schema, ...}
Every key of an object schema is required and unknown keys are errors, so a config file always
states everything explicitly (the code carries no defaults). Errors are reported by YAML path,
for example "recipes.SIN_DEMO.steps[1].s: must be > 0".

Accepted YAML subset: one document, plain mappings, sequences and scalars (no anchors, tags
or multi-document files are used by our configs).
"""

import sys
from typing import Any, Dict, List, Optional, Tuple

import yaml  # PyYAML


class ConfigError(Exception):
    def __init__(self, source: str, errors: List[str]) -> None:
        super().__init__("%s: invalid configuration:\n  %s" % (source, "\n  ".join(errors)))
        self.errors = errors


class Num:
    def __init__(
        self,
        lo: Optional[float] = None,
        hi: Optional[float] = None,
        lo_open: bool = False,
    ) -> None:
        self.lo, self.hi, self.lo_open = lo, hi, lo_open


class Int:
    def __init__(self, lo: Optional[int] = None, hi: Optional[int] = None) -> None:
        self.lo, self.hi = lo, hi


class Bool:
    pass


class Str:
    def __init__(self, choices: Optional[Tuple[str, ...]] = None, allow_empty: bool = False) -> None:
        self.choices, self.allow_empty = choices, allow_empty


class List_:
    def __init__(self, item: Any, min_len: int = 0) -> None:
        self.item, self.min_len = item, min_len


class Map:
    """Mapping with free keys; every value follows `value`."""

    def __init__(self, value: Any, min_len: int = 0) -> None:
        self.value, self.min_len = value, min_len


def _check(node: Any, schema: Any, path: str, errs: List[str]) -> None:
    def err(text: str) -> None:
        errs.append("%s: %s" % (path or "<root>", text))

    if isinstance(schema, dict):
        if not isinstance(node, dict):
            return err("mapping required")
        for key in schema:
            if key not in node:
                errs.append("%s: missing key" % (path + "." + key if path else key))
        for key, value in node.items():
            sub = path + "." + str(key) if path else str(key)
            if key not in schema:
                errs.append("%s: unknown key" % sub)
            else:
                _check(value, schema[key], sub, errs)
    elif isinstance(schema, Map):
        if not isinstance(node, dict):
            return err("mapping required")
        if len(node) < schema.min_len:
            err("at least %d entries required" % schema.min_len)
        for key, value in node.items():
            _check(value, schema.value, path + "." + str(key), errs)
    elif isinstance(schema, List_):
        if not isinstance(node, list):
            return err("list required")
        if len(node) < schema.min_len:
            err("at least %d entries required" % schema.min_len)
        for index, value in enumerate(node):
            _check(value, schema.item, "%s[%d]" % (path, index), errs)
    elif isinstance(schema, Bool):
        if not isinstance(node, bool):
            err("true or false required")
    elif isinstance(schema, Str):
        if not isinstance(node, str):
            err("string required")
        elif not node and not schema.allow_empty:
            err("must not be empty")
        elif schema.choices and node not in schema.choices:
            err("must be one of %s" % ", ".join(schema.choices))
    elif isinstance(schema, (Num, Int)):
        is_int = isinstance(schema, Int)
        ok = isinstance(node, int) if is_int else isinstance(node, (int, float))
        if not ok or isinstance(node, bool):
            return err("integer required" if is_int else "number required")
        if schema.lo is not None and (node < schema.lo or (getattr(schema, "lo_open", False) and node == schema.lo)):
            err("must be %s %s" % (">" if getattr(schema, "lo_open", False) else ">=", schema.lo))
        elif schema.hi is not None and node > schema.hi:
            err("must be <= %s" % schema.hi)
    else:  # pragma: no cover - a programming error in a schema
        raise TypeError("bad schema at %s" % path)


def validate_schema(doc: Any, schema: Any) -> List[str]:
    errs: List[str] = []
    _check(doc, schema, "", errs)
    return errs


def load(path: str, schema: Any, extra_checks: Any = None, source: str = "") -> Dict[str, Any]:
    """Parse `path`, check it against `schema`, then run `extra_checks(doc) -> [errors]` (cross-field rules).
    Raises ConfigError; the caller prints it and exits."""
    try:
        with open(path) as config_file:
            doc = yaml.safe_load(config_file)  # one document only: a second one raises
    except (OSError, yaml.YAMLError) as exc:
        raise ConfigError(path, [str(exc).replace("\n", " ")])
    errors = validate_schema(doc, schema)
    if not errors and extra_checks:
        errors = extra_checks(doc)
    if errors:
        raise ConfigError(source or path, errors)
    return doc


def config_path(default: str) -> str:
    """The only command-line input of a simulator: an optional path of the config file."""
    if len(sys.argv) > 2 or (len(sys.argv) == 2 and sys.argv[1].startswith("-")):
        sys.exit("usage: %s [config.yaml]   (default: %s)" % (sys.argv[0], default))
    return sys.argv[1] if len(sys.argv) == 2 else default
