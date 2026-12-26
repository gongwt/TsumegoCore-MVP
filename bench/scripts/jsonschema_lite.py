"""Minimal JSON Schema validator (draft 2020-12 subset), Python standard library only.

The project's Python tooling is locked to the 3.10+ standard library, so this module implements
exactly the keyword subset used by bench/schemas/*.schema.json. Any other validation keyword is a
SchemaError at load time, which catches typos such as ``requred`` instead of silently ignoring them.

Supported keywords:
  schema composition : $ref (local ``#/...`` pointers only), $defs, allOf, anyOf, oneOf, not, if/then/else
  objects            : type, properties, required, additionalProperties (bool), minProperties, maxProperties,
                       dependentRequired
  arrays             : items (schema or false), prefixItems, minItems, maxItems, uniqueItems
  strings            : minLength, maxLength, pattern
  numbers            : minimum, maximum, exclusiveMinimum, exclusiveMaximum, multipleOf
  any instance       : enum, const
Annotations such as $schema, $id, $title, $description, $comment, $default, $examples, $format and
$comment are accepted and ignored.
"""
from __future__ import annotations

import decimal
import math
import json
import re
import urllib.parse
from pathlib import Path
from typing import Any

ANNOTATIONS = {
    "$schema", "$id", "$anchor", "$title", "$description", "$comment", "$default", "$examples",
    "$deprecated", "readOnly", "writeOnly", "format",
    "title", "description", "default", "examples", "deprecated", "errorMessage",
}
TYPE_NAMES = ("null", "boolean", "integer", "number", "string", "array", "object")
KEYWORDS = ANNOTATIONS | {
    "$ref", "$defs", "allOf", "anyOf", "oneOf", "not", "if", "then", "else",
    "type", "properties", "required", "additionalProperties", "minProperties", "maxProperties", "dependentRequired",
    "items", "prefixItems", "minItems", "maxItems", "uniqueItems",
    "minLength", "maxLength", "pattern",
    "minimum", "maximum", "exclusiveMinimum", "exclusiveMaximum", "multipleOf",
    "enum", "const",
}


class SchemaError(Exception):
    """The schema itself is malformed or uses an unsupported keyword."""


class ValidationError(Exception):
    def __init__(self, path: str, message: str) -> None:
        self.path = path
        self.message = message
        super().__init__(f"{path or '$'}: {message}")


def format_path(path: tuple[Any, ...]) -> str:
    out = "$"
    for part in path:
        if isinstance(part, int):
            out += f"[{part}]"
        elif isinstance(part, str) and re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", part):
            out += f".{part}"
        else:
            out += f"[{json.dumps(part, ensure_ascii=False)}]"
    return out


def _shown(value: Any, as_json: bool = False) -> str:
    """A value for a message, as `str` or `json.dumps` gives it. Python refuses to print an integer with more
    digits than its limit; such an integer is named by its size instead of raising out of the validation."""
    try:
        return json.dumps(value, ensure_ascii=False) if as_json else str(value)
    except ValueError:
        return f"an integer of {len(decimal.Decimal(abs(value)).as_tuple().digits)} digits"


def is_json_number(value: Any) -> bool:
    return type(value) is int or (isinstance(value, float) and math.isfinite(value))


def type_matches(value: Any, type_name: str) -> bool:
    if type_name == "null":
        return value is None
    if type_name == "boolean":
        return isinstance(value, bool)
    if type_name == "integer":
        if isinstance(value, bool):
            return False
        # JSON Schema: a number with zero fractional part (3.0) is an integer value.
        return isinstance(value, int) or (isinstance(value, float) and value.is_integer())
    if type_name == "number":
        return is_json_number(value)
    if type_name == "string":
        return isinstance(value, str)
    if type_name == "array":
        return isinstance(value, list)
    if type_name == "object":
        return isinstance(value, dict)
    raise SchemaError(f"unknown type {type_name!r}")


def type_name_of(value: Any) -> str:
    if value is None:
        return "null"
    if isinstance(value, bool):
        return "boolean"
    if isinstance(value, int):
        return "integer"
    if isinstance(value, float):
        return "number"
    if isinstance(value, str):
        return "string"
    if isinstance(value, list):
        return "array"
    if isinstance(value, dict):
        return "object"
    return type(value).__name__


def json_equal(a: Any, b: Any) -> bool:
    """JSON equality: bool is distinct from numbers; 1 and 1.0 are equal."""
    if type(a) is str and type(b) is str:
        return a == b
    if isinstance(a, bool) or isinstance(b, bool):
        return isinstance(a, bool) and isinstance(b, bool) and a == b
    if is_json_number(a) and is_json_number(b):
        return a == b
    if type(a) is not type(b):
        return False
    if isinstance(a, dict):
        return a.keys() == b.keys() and all(json_equal(a[k], b[k]) for k in a)
    if isinstance(a, list):
        return len(a) == len(b) and all(json_equal(x, y) for x, y in zip(a, b))
    return a == b


def _resolve_pointer(root: dict, ref: str) -> Any:
    if not ref.startswith("#"):
        raise SchemaError(f"only local $ref pointers are supported, got {ref!r}")
    target: Any = root
    remainder = ref[1:]
    if remainder and remainder[0] != "/":
        raise SchemaError(f"unsupported $ref {ref!r}")
    for raw in remainder.split("/")[1:]:
        key = urllib.parse.unquote(raw).replace("~1", "/").replace("~0", "~")
        if isinstance(target, dict):
            if key not in target:
                raise SchemaError(f"unresolvable $ref {ref!r}")
            target = target[key]
        elif isinstance(target, list):
            target = target[int(key)]
        else:
            raise SchemaError(f"unresolvable $ref {ref!r}")
    return target


def _check(schema: Any, root: dict, where: str, seen: frozenset[int]) -> None:
    """Structural validation of the schema document itself."""
    if schema is True or schema is False:
        return
    if not isinstance(schema, dict):
        raise SchemaError(f"{where}: schema must be an object or boolean")
    if id(schema) in seen:
        raise SchemaError(f"{where}: cyclic schema document")
    seen = seen | {id(schema)}
    for key in schema:
        if key not in KEYWORDS:
            raise SchemaError(f"{where}: unsupported keyword {key!r}")

    def sub(value: Any, label: str) -> None:
        _check(value, root, f"{where}/{label}", seen)

    for key in ("properties", "$defs"):
        if key in schema:
            if not isinstance(schema[key], dict):
                raise SchemaError(f"{where}/{key}: must be an object")
            for name, value in schema[key].items():
                sub(value, f"{key}/{name}")
    for key in ("allOf", "anyOf", "oneOf", "prefixItems"):
        if key in schema:
            if not isinstance(schema[key], list) or not schema[key]:
                raise SchemaError(f"{where}/{key}: must be a non-empty array")
            for i, value in enumerate(schema[key]):
                sub(value, f"{key}[{i}]")
    for key in ("not", "if", "then", "else"):
        if key in schema:
            sub(schema[key], key)
    if "items" in schema:
        sub(schema["items"], "items")
    if "type" in schema:
        types = schema["type"] if isinstance(schema["type"], list) else [schema["type"]]
        if not types or any(t not in TYPE_NAMES for t in types):
            raise SchemaError(f"{where}/type: unknown type in {schema['type']!r}")
    if "required" in schema and (not isinstance(schema["required"], list)
                                 or any(not isinstance(x, str) for x in schema["required"])):
        raise SchemaError(f"{where}/required: must be an array of strings")
    if "enum" in schema and (not isinstance(schema["enum"], list) or not schema["enum"]):
        raise SchemaError(f"{where}/enum: must be a non-empty array")
    if "pattern" in schema:
        if not isinstance(schema["pattern"], str):
            raise SchemaError(f"{where}/pattern: must be a string")
        try:
            re.compile(schema["pattern"])
        except re.error as exc:
            raise SchemaError(f"{where}/pattern: invalid regex: {exc}") from exc
    for key in ("minLength", "maxLength", "minItems", "maxItems", "minProperties", "maxProperties"):
        if key in schema and not (isinstance(schema[key], int) and not isinstance(schema[key], bool) and schema[key] >= 0):
            raise SchemaError(f"{where}/{key}: must be a non-negative integer")
    for key in ("minimum", "maximum", "exclusiveMinimum", "exclusiveMaximum", "multipleOf"):
        if key in schema and not is_json_number(schema[key]):
            raise SchemaError(f"{where}/{key}: must be a number")
    if "uniqueItems" in schema and not isinstance(schema["uniqueItems"], bool):
        raise SchemaError(f"{where}/uniqueItems: must be a boolean")
    if "additionalProperties" in schema and not isinstance(schema["additionalProperties"], bool):
        sub(schema["additionalProperties"], "additionalProperties")
    if "dependentRequired" in schema:
        dr = schema["dependentRequired"]
        if not isinstance(dr, dict) or any(not isinstance(v, list) or any(not isinstance(x, str) for x in v) for v in dr.values()):
            raise SchemaError(f"{where}/dependentRequired: must map property names to arrays of strings")
    if "$ref" in schema:
        if not isinstance(schema["$ref"], str):
            raise SchemaError(f"{where}/$ref: must be a string")
        _resolve_pointer(root, schema["$ref"])


class Validator:
    def __init__(self, schema: dict[str, Any], name: str = "schema") -> None:
        if not isinstance(schema, dict):
            raise SchemaError(f"{name}: top-level schema must be an object")
        self.schema = schema
        self.name = name
        _check(schema, schema, name, frozenset())

    @classmethod
    def from_file(cls, path: str | Path) -> "Validator":
        path = Path(path)
        with open(path, "rb") as fh:
            text = fh.read().decode("utf-8")
        try:
            return cls(json.loads(text), name=path.name)
        except json.JSONDecodeError as exc:
            raise SchemaError(f"{path.name}: invalid JSON at line {exc.lineno}: {exc.msg}") from exc

    def validate(self, instance: Any, path: tuple[Any, ...] = ()) -> list[ValidationError]:
        errors: list[ValidationError] = []
        self._validate(self.schema, instance, path, errors)
        return errors

    def validate_or_raise(self, instance: Any, path: tuple[Any, ...] = ()) -> None:
        errors = self.validate(instance, path)
        if errors:
            raise errors[0]

    # ---- internals -------------------------------------------------------------------------------
    def _validate(self, schema: Any, value: Any, path: tuple[Any, ...], errors: list[ValidationError]) -> None:
        if schema is True:
            return
        if schema is False:
            errors.append(ValidationError(format_path(path), f"schema is false (no value allowed), got {type_name_of(value)}"))
            return
        if "$ref" in schema:
            target = _resolve_pointer(self.schema, schema["$ref"])
            self._validate(target, value, path, errors)

        if "type" in schema:
            types = schema["type"] if isinstance(schema["type"], list) else [schema["type"]]
            if not any(type_matches(value, t) for t in types):
                errors.append(ValidationError(format_path(path), f"expected {' or '.join(types)}, got {type_name_of(value)}"))
                return

        if "enum" in schema and not any(json_equal(value, e) for e in schema["enum"]):
            allowed = ", ".join(json.dumps(e, ensure_ascii=False) for e in schema["enum"])
            errors.append(ValidationError(format_path(path), f"{_shown(value, as_json=True)} is not one of [{allowed}]"))
        if "const" in schema and not json_equal(value, schema["const"]):
            errors.append(ValidationError(format_path(path), f"expected const {json.dumps(schema['const'])}, got {_shown(value, as_json=True)}"))

        if isinstance(value, dict):
            self._validate_object(schema, value, path, errors)
        elif isinstance(value, list):
            self._validate_array(schema, value, path, errors)
        elif isinstance(value, str):
            self._validate_string(schema, value, path, errors)
        elif is_json_number(value):
            self._validate_number(schema, value, path, errors)

        for key in ("allOf", "anyOf", "oneOf"):
            if key in schema:
                results = [self._collect(sub, value, path) for sub in schema[key]]
                if key == "allOf":
                    for sub_errors in results:
                        errors.extend(sub_errors)
                elif key == "anyOf":
                    if all(results):
                        errors.append(ValidationError(format_path(path), "does not match any schema in anyOf"))
                elif sum(1 for r in results if not r) != 1:
                    errors.append(ValidationError(format_path(path), f"must match exactly one of {len(schema[key])} schemas in oneOf"))
        if "not" in schema and not self._collect(schema["not"], value, path):
            # errorMessage is a project extension: it may sit on the `not` schema or inside its argument.
            nested = schema["not"].get("errorMessage") if isinstance(schema["not"], dict) else None
            errors.append(ValidationError(format_path(path), str(schema.get("errorMessage", nested or "must not match the schema in not"))))
        if "if" in schema:
            # _collect returns violations, so the condition holds when the list is empty.
            if not self._collect(schema["if"], value, path):
                if "then" in schema:
                    errors.extend(self._collect(schema["then"], value, path))
            elif "else" in schema:
                errors.extend(self._collect(schema["else"], value, path))

    def _collect(self, schema: Any, value: Any, path: tuple[Any, ...]) -> list[ValidationError]:
        errors: list[ValidationError] = []
        self._validate(schema, value, path, errors)
        return errors

    def _validate_object(self, schema: dict, value: dict, path: tuple[Any, ...], errors: list[ValidationError]) -> None:
        props = schema.get("properties", {})
        for name in schema.get("required", []):
            if name not in value:
                errors.append(ValidationError(format_path(path + (name,)), "required property is missing"))
        for name, sub in props.items():
            if name in value:
                self._validate(sub, value[name], path + (name,), errors)
        additional = schema.get("additionalProperties", True)
        if additional is False:
            known = set(props)
            for name in value:
                if name not in known:
                    errors.append(ValidationError(format_path(path + (name,)), "unexpected property (additionalProperties is false)"))
        elif additional is not True:
            for name in value:
                if name not in props:
                    self._validate(additional, value[name], path + (name,), errors)
        if "minProperties" in schema and len(value) < schema["minProperties"]:
            errors.append(ValidationError(format_path(path), f"expected at least {schema['minProperties']} properties, got {len(value)}"))
        if "maxProperties" in schema and len(value) > schema["maxProperties"]:
            errors.append(ValidationError(format_path(path), f"expected at most {schema['maxProperties']} properties, got {len(value)}"))
        for trigger, needed in schema.get("dependentRequired", {}).items():
            if trigger in value:
                for name in needed:
                    if name not in value:
                        errors.append(ValidationError(format_path(path + (name,)), f"required when {trigger!r} is present"))

    def _validate_array(self, schema: dict, value: list, path: tuple[Any, ...], errors: list[ValidationError]) -> None:
        prefix = schema.get("prefixItems", [])
        for i, sub in enumerate(prefix):
            if i < len(value):
                self._validate(sub, value[i], path + (i,), errors)
        if "items" in schema and len(value) > len(prefix):
            for i in range(len(prefix), len(value)):
                self._validate(schema["items"], value[i], path + (i,), errors)
        if "minItems" in schema and len(value) < schema["minItems"]:
            errors.append(ValidationError(format_path(path), f"expected at least {schema['minItems']} items, got {len(value)}"))
        if "maxItems" in schema and len(value) > schema["maxItems"]:
            errors.append(ValidationError(format_path(path), f"expected at most {schema['maxItems']} items, got {len(value)}"))
        if schema.get("uniqueItems"):
            for i in range(len(value)):
                for j in range(i + 1, len(value)):
                    if json_equal(value[i], value[j]):
                        errors.append(ValidationError(format_path(path + (i,)), f"duplicates item at index {j} (uniqueItems)"))
                        break

    def _validate_string(self, schema: dict, value: str, path: tuple[Any, ...], errors: list[ValidationError]) -> None:
        if "minLength" in schema and len(value) < schema["minLength"]:
            errors.append(ValidationError(format_path(path), f"string is shorter than {schema['minLength']}"))
        if "maxLength" in schema and len(value) > schema["maxLength"]:
            errors.append(ValidationError(format_path(path), f"string is longer than {schema['maxLength']}"))
        if "pattern" in schema and re.search(schema["pattern"], value) is None:
            errors.append(ValidationError(format_path(path), f"{value!r} does not match pattern {schema['pattern']!r}"))

    def _validate_number(self, schema: dict, value: int | float, path: tuple[Any, ...], errors: list[ValidationError]) -> None:
        if "minimum" in schema and value < schema["minimum"]:
            errors.append(ValidationError(format_path(path), f"{_shown(value)} is less than minimum {schema['minimum']}"))
        if "maximum" in schema and value > schema["maximum"]:
            errors.append(ValidationError(format_path(path), f"{_shown(value)} is greater than maximum {schema['maximum']}"))
        if "exclusiveMinimum" in schema and value <= schema["exclusiveMinimum"]:
            errors.append(ValidationError(format_path(path), f"{_shown(value)} is not greater than {schema['exclusiveMinimum']}"))
        if "exclusiveMaximum" in schema and value >= schema["exclusiveMaximum"]:
            errors.append(ValidationError(format_path(path), f"{_shown(value)} is not less than {schema['exclusiveMaximum']}"))
        if "multipleOf" in schema:
            quotient = value / schema["multipleOf"]
            if abs(quotient - round(quotient)) > 1e-9:
                errors.append(ValidationError(format_path(path), f"{_shown(value)} is not a multiple of {schema['multipleOf']}"))


def validate(instance: Any, schema: dict[str, Any]) -> list[ValidationError]:
    """Convenience one-shot validation; the schema is structurally checked on every call."""
    return Validator(schema).validate(instance)
