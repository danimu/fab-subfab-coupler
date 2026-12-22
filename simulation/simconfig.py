"""Every key of an object schema is required and unknown keys are errors, so the code carries no defaults."""

import sys
from typing import Any, Dict, List, Optional, Tuple

import yaml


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
    def __init__(self, value: Any, min_len: int = 0) -> None:
        self.value, self.min_len = value, min_len


def _check(node: Any, schema: Any, path: str, errors: List[str]) -> None:
    def add_error(text: str) -> None:
        errors.append("%s: %s" % (path or "<root>", text))

    if isinstance(schema, dict):
        if not isinstance(node, dict):
            return add_error("mapping required")
        for key in schema:
            if key not in node:
                errors.append("%s: missing key" % (path + "." + key if path else key))
        for key, value in node.items():
            child_path = path + "." + str(key) if path else str(key)
            if key not in schema:
                errors.append("%s: unknown key" % child_path)
            else:
                _check(value, schema[key], child_path, errors)
    elif isinstance(schema, Map):
        if not isinstance(node, dict):
            return add_error("mapping required")
        if len(node) < schema.min_len:
            add_error("at least %d entries required" % schema.min_len)
        for key, value in node.items():
            _check(value, schema.value, path + "." + str(key), errors)
    elif isinstance(schema, List_):
        if not isinstance(node, list):
            return add_error("list required")
        if len(node) < schema.min_len:
            add_error("at least %d entries required" % schema.min_len)
        for index, value in enumerate(node):
            _check(value, schema.item, "%s[%d]" % (path, index), errors)
    elif isinstance(schema, Bool):
        if not isinstance(node, bool):
            add_error("true or false required")
    elif isinstance(schema, Str):
        if not isinstance(node, str):
            add_error("string required")
        elif not node and not schema.allow_empty:
            add_error("must not be empty")
        elif schema.choices and node not in schema.choices:
            add_error("must be one of %s" % ", ".join(schema.choices))
    elif isinstance(schema, (Num, Int)):
        is_int = isinstance(schema, Int)
        ok = isinstance(node, int) if is_int else isinstance(node, (int, float))
        if not ok or isinstance(node, bool):
            return add_error("integer required" if is_int else "number required")
        if schema.lo is not None and (node < schema.lo or (getattr(schema, "lo_open", False) and node == schema.lo)):
            add_error("must be %s %s" % (">" if getattr(schema, "lo_open", False) else ">=", schema.lo))
        elif schema.hi is not None and node > schema.hi:
            add_error("must be <= %s" % schema.hi)
    else:
        raise TypeError("bad schema at %s" % path)


def validate_schema(document: Any, schema: Any) -> List[str]:
    errors: List[str] = []
    _check(document, schema, "", errors)
    return errors


def load(path: str, schema: Any, extra_checks: Any = None, source: str = "") -> Dict[str, Any]:
    try:
        with open(path) as config_file:
            document = yaml.safe_load(config_file)  # one document only: a second one raises
    except (OSError, yaml.YAMLError) as load_error:
        raise ConfigError(path, [str(load_error).replace("\n", " ")])
    errors = validate_schema(document, schema)
    if not errors and extra_checks:
        errors = extra_checks(document)
    if errors:
        raise ConfigError(source or path, errors)
    return document


def config_path(default: str) -> str:
    if len(sys.argv) > 2 or (len(sys.argv) == 2 and sys.argv[1].startswith("-")):
        sys.exit("usage: %s [config.yaml]   (default: %s)" % (sys.argv[0], default))
    return sys.argv[1] if len(sys.argv) == 2 else default
