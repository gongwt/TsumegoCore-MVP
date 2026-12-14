"""Tests for jsonschema_lite: keyword semantics, strictness and error reporting."""
import json
import pathlib
import sys
import unittest

SCRIPTS = pathlib.Path(__file__).resolve().parents[1]
sys.path.insert(0, str(SCRIPTS))
import jsonschema_lite as jl  # noqa: E402

SCHEMAS = SCRIPTS.parent / "schemas"


class SchemaLoadingTest(unittest.TestCase):
    def test_all_project_schemas_load(self):
        names = sorted(p.name for p in SCHEMAS.glob("*.schema.json"))
        self.assertEqual(len(names), 6, names)
        for name in names:
            with self.subTest(schema=name):
                jl.Validator.from_file(SCHEMAS / name)

    def test_unsupported_keyword_is_rejected(self):
        with self.assertRaises(jl.SchemaError):
            jl.Validator({"type": "object", "requred": ["a"]})

    def test_broken_regex_is_rejected(self):
        with self.assertRaises(jl.SchemaError):
            jl.Validator({"pattern": "("})

    def test_external_ref_is_rejected(self):
        with self.assertRaises(jl.SchemaError):
            jl.Validator({"$ref": "other.json#/x"})

    def test_broken_json_reports_line(self):
        import tempfile
        with tempfile.TemporaryDirectory() as tmp:
            bad = pathlib.Path(tmp) / "bad.schema.json"
            bad.write_text("{\n  \"type\": \"object\"\n  \"x\": 1\n}", encoding="utf-8")
            with self.assertRaises(jl.SchemaError) as ctx:
                jl.Validator.from_file(bad)
            self.assertIn("line 3", str(ctx.exception))


class KeywordTest(unittest.TestCase):
    def validate(self, schema, value):
        return jl.Validator(schema).validate(value)

    def test_types_are_json_strict(self):
        schema = {"type": "integer"}
        self.assertEqual(self.validate(schema, 3), [])
        self.assertEqual(self.validate(schema, 3.0), [])   # JSON: 3.0 is an integer value
        self.assertTrue(self.validate(schema, True))       # bool is not an integer
        self.assertTrue(self.validate(schema, 3.5))
        self.assertTrue(self.validate({"type": "number"}, True))
        self.assertEqual(self.validate({"type": ["string", "null"]}, None), [])

    def test_messages_name_an_integer_too_long_to_print(self):
        # Python limits the decimal string of an integer (4300 digits by default). A message that would
        # carry such an integer names its size instead of raising out of the validation.
        def messages(schema, value):
            return [(e.path, e.message) for e in self.validate(schema, value)]

        huge = 10 ** 5000
        self.assertEqual(messages({"minimum": 0}, -huge),
                         [("$", "an integer of 5001 digits is less than minimum 0")])
        self.assertEqual(messages({"const": 1}, huge), [("$", "expected const 1, got an integer of 5001 digits")])
        self.assertEqual(messages({"enum": [1, 2]}, -huge), [("$", "an integer of 5001 digits is not one of [1, 2]")])
        # What Python can print is printed as before.
        self.assertEqual(messages({"minimum": 0}, -12), [("$", "-12 is less than minimum 0")])
        self.assertEqual(messages({"minimum": 0}, -0.5), [("$", "-0.5 is less than minimum 0")])
        self.assertEqual(messages({"enum": [1, 2]}, 3), [("$", "3 is not one of [1, 2]")])
        self.assertEqual(messages({"const": 1}, 1.5), [("$", "expected const 1, got 1.5")])

    def test_enum_const_and_unique_items(self):
        schema = {"enum": ["a", 1, None]}
        self.assertEqual(self.validate(schema, None), [])
        self.assertTrue(self.validate(schema, True), "bool must not equal 1 in enum")
        self.assertTrue(self.validate({"const": 1}, True))
        # JSON equality: 1 and true are distinct values; 1 and 1.0 are the same value.
        self.assertEqual(self.validate({"type": "array", "uniqueItems": True}, [1, True]), [])
        self.assertTrue(self.validate({"type": "array", "uniqueItems": True}, [1, 1.0]))
        self.assertTrue(self.validate({"type": "array", "uniqueItems": True}, [1, 1]))
        self.assertEqual(self.validate({"type": "array", "uniqueItems": True}, [1, 2]), [])

    def test_prefix_items_and_items_false(self):
        schema = {"type": "array", "prefixItems": [{"enum": ["B", "W"]}, {"type": "string"}], "items": False,
                  "minItems": 2, "maxItems": 2}
        self.assertEqual(self.validate(schema, ["B", "pd"]), [])
        self.assertTrue(self.validate(schema, ["b", "pd"]))     # enum is case sensitive
        self.assertTrue(self.validate(schema, ["B", "pd", "x"]))
        self.assertTrue(self.validate(schema, ["B"]))

    def test_conditional_logic(self):
        schema = {"type": "object",
                  "if": {"properties": {"mode": {"const": "on"}}, "required": ["mode"]},
                  "then": {"required": ["level"]},
                  "else": {"not": {"required": ["level"], "errorMessage": "level only with mode=on"}}}
        self.assertEqual(self.validate(schema, {"mode": "on", "level": 1}), [])
        # "mode" is absent: `if` fails on required -> else branch -> "level" is not allowed.
        self.assertTrue(self.validate(schema, {"level": 1}))
        self.assertEqual(self.validate(schema, {}), [])
        errors = self.validate(schema, {"mode": "off", "level": 1})
        self.assertEqual(len(errors), 1)
        self.assertEqual(errors[0].message, "level only with mode=on")
        then_errors = self.validate(schema, {"mode": "on"})
        self.assertEqual([(e.path, e.message) for e in then_errors], [("$.level", "required property is missing")])

    def test_any_of_one_of_all_of_not(self):
        self.assertEqual(self.validate({"anyOf": [{"type": "string"}, {"type": "integer"}]}, 3), [])
        self.assertTrue(self.validate({"anyOf": [{"type": "string"}, {"type": "integer"}]}, 3.5))
        self.assertEqual(self.validate({"oneOf": [{"type": "string"}, {"type": "integer"}]}, "x"), [])
        self.assertTrue(self.validate({"oneOf": [{"type": "number"}, {"type": "integer"}]}, 1))  # matches both
        self.assertTrue(self.validate({"allOf": [{"minimum": 1}, {"maximum": 5}]}, 7))
        self.assertTrue(self.validate({"not": {"type": "object"}}, {}))

    def test_numbers_strings_and_objects(self):
        schema = {"type": "object", "additionalProperties": False, "required": ["a"],
                  "properties": {"a": {"type": "integer", "minimum": 1, "maximum": 64},
                                 "b": {"type": ["number", "null"], "exclusiveMinimum": 0},
                                 "c": {"type": "string", "pattern": "^[a-s]{2}$", "maxLength": 2}},
                  "dependentRequired": {"a": ["c"]},
                  "minProperties": 2}
        self.assertEqual(self.validate(schema, {"a": 5, "c": "ab"}), [])
        self.assertTrue(self.validate(schema, {"a": 0, "c": "ab"}))
        self.assertTrue(self.validate(schema, {"a": 65, "c": "ab"}))
        self.assertTrue(self.validate(schema, {"a": 5, "c": "ab", "b": 0}))
        self.assertEqual(self.validate(schema, {"a": 5, "c": "ab", "b": None}), [])
        self.assertTrue(self.validate(schema, {"a": 5, "c": "zz"}))
        self.assertTrue(self.validate(schema, {"a": 5, "c": "ab", "d": 1}))
        self.assertTrue(self.validate(schema, {"a": 5}))
        self.assertTrue(self.validate(schema, {"a": 5, "c": "abc"}))

    def test_additional_properties_as_schema(self):
        schema = {"type": "object", "additionalProperties": {"type": "number"}}
        self.assertEqual(self.validate(schema, {"x": 1.5, "y": 2}), [])
        self.assertTrue(self.validate(schema, {"x": "1"}))

    def test_ref_and_defs(self):
        schema = {"$defs": {"coord": {"type": "string", "pattern": "^[a-s]{2}$"}},
                  "type": "array", "items": {"$ref": "#/$defs/coord"}}
        self.assertEqual(self.validate(schema, ["aa", "ss"]), [])
        errors = self.validate(schema, ["aa", "zz"])
        self.assertEqual(errors[0].path, "$[1]")

    def test_error_path_formatting(self):
        schema = {"type": "object", "properties": {"candidates": {"type": "array", "items": {
            "type": "object", "properties": {"move": {"type": "string", "pattern": "^[a-s]{2}$"}}}}}}
        errors = self.validate(schema, {"candidates": [{"move": "ok"}, {"move": "nope"}]})
        self.assertEqual(str(errors[0]), "$.candidates[1].move: 'nope' does not match pattern '^[a-s]{2}$'")

    def test_boolean_schemas(self):
        self.assertEqual(self.validate({"items": False}, []), [])
        self.assertTrue(self.validate({"items": False}, [1]))
        self.assertEqual(self.validate({"properties": {"a": True, "b": False}}, {"a": 1}), [])
        self.assertTrue(self.validate({"properties": {"a": True, "b": False}}, {"b": 1}))
        with self.assertRaises(jl.SchemaError):
            jl.Validator(True)  # the top-level schema must be an object


class SchemaSelfConsistencyTest(unittest.TestCase):
    def test_every_project_schema_self_describes_supported_keywords(self):
        # Loading already proves the keyword subset; make sure each schema declares the dialect we implement.
        for path in SCHEMAS.glob("*.schema.json"):
            with self.subTest(schema=path.name):
                doc = json.loads(path.read_text(encoding="utf-8"))
                self.assertEqual(doc["$schema"], "https://json-schema.org/draft/2020-12/schema")
                self.assertIn("$id", doc)


if __name__ == "__main__":
    unittest.main()
