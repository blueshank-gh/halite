local codecs = halite.codecs
local toml = codecs.toml
local yaml = codecs.yaml

assert(type(toml) == "table" and type(toml.encode) == "function" and type(toml.decode) == "function")
assert(type(yaml) == "table" and type(yaml.encode) == "function" and type(yaml.decode) == "function")

local toml_text = [=[
title = "Halite"
enabled = true
count = 42
ratio = 1.5
tags = ["storage", "lua"]
created = 2026-12-27T20:00:00Z

[owner]
name = "Ada"

[servers.alpha]
ip = "10.0.0.1"

[[items]]
name = "rock"
qty = 2

[[items]]
name = "salt"
qty = 4
]=]

local toml_doc = assert(toml.decode(toml_text))
assert(toml_doc.title == "Halite" and toml_doc.enabled == true)
assert(toml_doc.count == 42 and toml_doc.ratio == 1.5)
assert(type(toml_doc.tags) == "table" and #toml_doc.tags == 2 and toml_doc.tags[2] == "lua")
assert(type(toml_doc.created) == "string" and toml_doc.created:find("2026-12-27", 1, true) ~= nil)
assert(toml_doc.owner.name == "Ada")
assert(toml_doc.servers.alpha.ip == "10.0.0.1")
assert(#toml_doc.items == 2 and toml_doc.items[1].name == "rock" and toml_doc.items[2].qty == 4)

local toml_source = {
    title = "Halite: \"storage\"\nline",
    enabled = false,
    count = 7,
    ratio = 2.5,
    tags = { "a", "b" },
    empty = {},
    owner = { name = "Ada", active = true },
    items = {
        { name = "rock", qty = 2 },
        { name = "salt", qty = 4 },
    },
}
local encoded_toml = assert(toml.encode(toml_source))
assert(encoded_toml:find("[[items]]", 1, true) ~= nil)
local toml_roundtrip = assert(toml.decode(encoded_toml))
assert(toml_roundtrip.title == toml_source.title)
assert(toml_roundtrip.enabled == false and toml_roundtrip.count == 7 and toml_roundtrip.ratio == 2.5)
assert(#toml_roundtrip.tags == 2 and toml_roundtrip.tags[1] == "a")
assert(type(toml_roundtrip.empty) == "table" and next(toml_roundtrip.empty) == nil)
assert(toml_roundtrip.owner.name == "Ada" and toml_roundtrip.owner.active == true)
assert(#toml_roundtrip.items == 2 and toml_roundtrip.items[2].name == "salt")

local toml_ordered = assert(toml.encode({ b = 2, a = 1 }))
assert(toml_ordered:find("a = 1", 1, true) < toml_ordered:find("b = 2", 1, true))

local toml_empty = assert(toml.decode("# comment only\n"))
assert(type(toml_empty) == "table" and next(toml_empty) == nil)

local toml_bad_array, toml_bad_array_err = toml.encode({ 1, 2 })
assert(toml_bad_array == nil and toml_bad_array_err.code == "invalid_argument")
local toml_bad_root, toml_bad_root_err = toml.encode("value")
assert(toml_bad_root == nil and toml_bad_root_err.code == "invalid_argument")
local toml_bad_value, toml_bad_value_err = toml.encode({ f = function() end })
assert(toml_bad_value == nil and toml_bad_value_err.code == "invalid_argument")
local toml_bad_number, toml_bad_number_err = toml.encode({ value = 0 / 0 })
assert(toml_bad_number == nil and toml_bad_number_err.code == "invalid_argument")
local toml_sparse, toml_sparse_err = toml.encode({ [1] = 1, [3] = 3 })
assert(toml_sparse == nil and toml_sparse_err.code == "invalid_argument")
local toml_mixed, toml_mixed_err = toml.encode({ a = 1, [1] = 2 })
assert(toml_mixed == nil and toml_mixed_err.code == "invalid_argument")
local toml_cycle = {}
toml_cycle.self = toml_cycle
local toml_cycle_value, toml_cycle_err = toml.encode(toml_cycle)
assert(toml_cycle_value == nil and toml_cycle_err.code == "invalid_argument")

local toml_bad_text, toml_bad_text_err = toml.decode("a = ")
assert(toml_bad_text == nil and toml_bad_text_err.code == "toml_error")
assert(toml_bad_text_err.module == "codecs")
local toml_limited, toml_limited_err = toml.decode(encoded_toml, { max_input_bytes = 8 })
assert(toml_limited == nil and toml_limited_err.code == "toml_error")
local function nested_inline_toml(level)
    if level == 1 then
        return "{ a = 1 }"
    end
    return "{ a = " .. nested_inline_toml(level - 1) .. " }"
end
local deeply_nested_toml = "x = " .. nested_inline_toml(12)
local toml_deep, toml_deep_err = toml.decode(deeply_nested_toml, { depth_limit = 4 })
assert(toml_deep == nil and toml_deep_err.code == "toml_error")
local toml_allowed = assert(toml.decode(deeply_nested_toml, { depth_limit = 20 }))
assert(toml_allowed.x.a.a.a.a.a ~= nil)
local toml_bad_depth, toml_bad_depth_err = toml.decode("a = 1", { depth_limit = 0 })
assert(toml_bad_depth == nil and toml_bad_depth_err.code == "invalid_argument")
local toml_bad_options, toml_bad_options_err = toml.decode("a = 1", "options")
assert(toml_bad_options == nil and toml_bad_options_err.code == "invalid_argument")

local yaml_text = [[
name: halite
enabled: true
count: 3
ratio: 1.5
nothing: null
list:
  - one
  - two
nested:
  key: value
flow: {a: 1, b: [2, 3]}
base: &base
  x: 1
copy: *base
]]
local yaml_doc = assert(yaml.decode(yaml_text))
assert(yaml_doc.name == "halite" and yaml_doc.enabled == true)
assert(yaml_doc.count == 3 and yaml_doc.ratio == 1.5)
assert(yaml_doc.nothing == nil)
assert(#yaml_doc.list == 2 and yaml_doc.list[1] == "one" and yaml_doc.list[2] == "two")
assert(yaml_doc.nested.key == "value")
assert(yaml_doc.flow.a == 1 and yaml_doc.flow.b[2] == 3)
assert(yaml_doc.base.x == 1 and yaml_doc.copy.x == 1)

local yaml_keys = assert(yaml.decode("1: one\ntrue: yes\n"))
assert(yaml_keys[1] == "one" and yaml_keys[true] == "yes")

local yaml_bad_key, yaml_bad_key_err = yaml.decode("? [1, 2]\n: value\n")
assert(yaml_bad_key == nil and yaml_bad_key_err.code == "yaml_error")
local yaml_null_key, yaml_null_key_err = yaml.decode("null: value\n")
assert(yaml_null_key == nil and yaml_null_key_err.code == "yaml_error")

local yaml_scalar = assert(yaml.decode("hello"))
assert(yaml_scalar == "hello")
local yaml_number = assert(yaml.decode("42"))
assert(yaml_number == 42)
local yaml_sequence = assert(yaml.decode("[1, 2, 3]"))
assert(#yaml_sequence == 3 and yaml_sequence[3] == 3)

local yaml_source = {
    name = "halite",
    enabled = false,
    count = 12,
    ratio = 0.25,
    items = { "one", "two", "three" },
    nested = { key = "value: with colon", empty = {} },
}
local encoded_yaml = assert(yaml.encode(yaml_source))
local yaml_roundtrip = assert(yaml.decode(encoded_yaml))
assert(yaml_roundtrip.name == "halite" and yaml_roundtrip.enabled == false)
assert(yaml_roundtrip.count == 12 and yaml_roundtrip.ratio == 0.25)
assert(#yaml_roundtrip.items == 3 and yaml_roundtrip.items[2] == "two")
assert(yaml_roundtrip.nested.key == "value: with colon")
assert(type(yaml_roundtrip.nested.empty) == "table" and next(yaml_roundtrip.nested.empty) == nil)

local yaml_scalar_text = assert(yaml.encode("hello: world"))
assert(yaml.decode(yaml_scalar_text) == "hello: world")
local yaml_null_text = assert(yaml.encode(nil))
local yaml_null_value, yaml_null_err = yaml.decode(yaml_null_text)
assert(yaml_null_value == nil and yaml_null_err == nil)

local yaml_ordered = assert(yaml.encode({ b = 2, a = 1 }))
assert(yaml_ordered:find("a: 1", 1, true) < yaml_ordered:find("b: 2", 1, true))

local yaml_bad_value, yaml_bad_value_err = yaml.encode({ f = function() end })
assert(yaml_bad_value == nil and yaml_bad_value_err.code == "invalid_argument")
local yaml_bad_number, yaml_bad_number_err = yaml.encode({ value = 0 / 0 })
assert(yaml_bad_number == nil and yaml_bad_number_err.code == "invalid_argument")
local yaml_sparse, yaml_sparse_err = yaml.encode({ [1] = 1, [3] = 3 })
assert(yaml_sparse == nil and yaml_sparse_err.code == "invalid_argument")
local yaml_mixed, yaml_mixed_err = yaml.encode({ a = 1, [1] = 2 })
assert(yaml_mixed == nil and yaml_mixed_err.code == "invalid_argument")
local yaml_cycle = {}
yaml_cycle.self = yaml_cycle
local yaml_cycle_value, yaml_cycle_err = yaml.encode(yaml_cycle)
assert(yaml_cycle_value == nil and yaml_cycle_err.code == "invalid_argument")

local yaml_bad_text, yaml_bad_text_err = yaml.decode("a: [1, 2")
assert(yaml_bad_text == nil and yaml_bad_text_err.code == "yaml_error")
assert(yaml_bad_text_err.module == "codecs")
local yaml_limited, yaml_limited_err = yaml.decode(yaml_text, { max_input_bytes = 8 })
assert(yaml_limited == nil and yaml_limited_err.code == "yaml_error")
local deeply_nested_yaml = string.rep("[", 10) .. "1" .. string.rep("]", 10)
local yaml_deep, yaml_deep_err = yaml.decode(deeply_nested_yaml, { depth_limit = 3 })
assert(yaml_deep == nil and yaml_deep_err.code == "yaml_error")
local yaml_allowed = assert(yaml.decode(deeply_nested_yaml, { depth_limit = 20 }))
local cursor = yaml_allowed
for _ = 1, 10 do
    cursor = cursor[1]
end
assert(cursor == 1)
local yaml_bad_depth, yaml_bad_depth_err = yaml.decode("a: 1", { depth_limit = 0 })
assert(yaml_bad_depth == nil and yaml_bad_depth_err.code == "invalid_argument")
local yaml_bad_options, yaml_bad_options_err = yaml.decode("a: 1", "options")
assert(yaml_bad_options == nil and yaml_bad_options_err.code == "invalid_argument")

print("toml and yaml tests ok")
