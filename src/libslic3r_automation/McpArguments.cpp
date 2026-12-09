#include "McpArguments.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <exception>

namespace Slic3r { namespace Automation {

namespace {

std::string json_type_name(const nlohmann::json& v)
{
    if (v.is_null()) return "null";
    if (v.is_boolean()) return "boolean";
    if (v.is_number_integer()) return "integer";
    if (v.is_number()) return "number";
    if (v.is_string()) return "string";
    if (v.is_array()) return "array";
    if (v.is_object()) return "object";
    return "unknown";
}

bool schema_allows_type(const nlohmann::json& prop_schema, const std::string& expected)
{
    if (!prop_schema.contains("type"))
        return false;
    const auto& t = prop_schema["type"];
    if (t.is_string())
        return t.get<std::string>() == expected;
    if (t.is_array()) {
        for (const auto& item : t) {
            if (item.is_string() && item.get<std::string>() == expected)
                return true;
        }
    }
    return false;
}

bool value_matches_type(const nlohmann::json& v, const std::string& expected)
{
    if (expected == "string") return v.is_string();
    if (expected == "boolean") return v.is_boolean();
    if (expected == "integer") {
        if (v.is_number_integer())
            return true;
        if (v.is_number_float()) {
            const double d = v.get<double>();
            return std::isfinite(d) && std::floor(d) == d;
        }
        return false;
    }
    if (expected == "number") return v.is_number();
    if (expected == "array") return v.is_array();
    if (expected == "object") return v.is_object();
    if (expected == "null") return v.is_null();
    return true;
}

bool try_parse_bool(const std::string& s, bool& out)
{
    std::string low;
    low.reserve(s.size());
    for (unsigned char c : s)
        low.push_back(static_cast<char>(std::tolower(c)));
    if (low == "true" || low == "1" || low == "yes") {
        out = true;
        return true;
    }
    if (low == "false" || low == "0" || low == "no") {
        out = false;
        return true;
    }
    return false;
}

bool try_parse_int64(const std::string& s, int64_t& out)
{
    if (s.empty())
        return false;
    try {
        std::size_t idx = 0;
        const long long v = std::stoll(s, &idx, 10);
        if (idx == s.size()) {
            out = static_cast<int64_t>(v);
            return true;
        }
    } catch (const std::exception&) {}
    return false;
}

bool try_parse_double(const std::string& s, double& out)
{
    if (s.empty())
        return false;
    try {
        std::size_t idx = 0;
        const double v = std::stod(s, &idx);
        if (idx == s.size() && std::isfinite(v)) {
            out = v;
            return true;
        }
    } catch (const std::exception&) {}
    return false;
}

} // namespace

void normalize_arguments(const NativeCommand& command, nlohmann::json& args)
{
    if (args.is_null())
        args = nlohmann::json::object();
    if (!args.is_object())
        return;

    const auto& schema = command.input_schema;
    if (!schema.is_object() || !schema.contains("properties") || !schema["properties"].is_object())
        return;
    const auto& props = schema["properties"];

    for (auto& [key, val] : args.items()) {
        if (!props.contains(key) || !props[key].is_object())
            continue;
        const auto& prop = props[key];
        if (val.is_string()) {
            const std::string s = val.get<std::string>();
            if (schema_allows_type(prop, "boolean")) {
                bool b = false;
                if (try_parse_bool(s, b))
                    val = b;
            } else if (schema_allows_type(prop, "integer")) {
                int64_t i = 0;
                if (try_parse_int64(s, i))
                    val = i;
            } else if (schema_allows_type(prop, "number")) {
                double d = 0.0;
                if (try_parse_double(s, d))
                    val = d;
            }
        }
    }
}

std::string validate_arguments(const NativeCommand& command, const nlohmann::json& args)
{
    if (!args.is_object())
        return "Arguments must be a JSON object (got " + json_type_name(args) + ")";

    const auto& schema = command.input_schema;
    if (!schema.is_object())
        return {};

    if (schema.contains("required") && schema["required"].is_array()) {
        for (const auto& req : schema["required"]) {
            if (!req.is_string())
                continue;
            const std::string name = req.get<std::string>();
            if (!args.contains(name) || args[name].is_null())
                return "Missing required argument: '" + name + "'";
        }
    }

    const nlohmann::json props = (schema.contains("properties") && schema["properties"].is_object())
                                     ? schema["properties"]
                                     : nlohmann::json::object();

    const bool reject_unknown = schema.contains("additionalProperties")
                                && schema["additionalProperties"].is_boolean()
                                && !schema["additionalProperties"].get<bool>();

    for (const auto& [key, val] : args.items()) {
        if (!props.contains(key)) {
            if (reject_unknown)
                return "Unknown argument: '" + key + "'";
            continue;
        }
        const auto& prop = props[key];
        if (!prop.is_object())
            continue;

        if (prop.contains("type")) {
            bool matched = false;
            const auto& t = prop["type"];
            if (t.is_string()) {
                matched = value_matches_type(val, t.get<std::string>());
            } else if (t.is_array()) {
                for (const auto& item : t) {
                    if (item.is_string() && value_matches_type(val, item.get<std::string>())) {
                        matched = true;
                        break;
                    }
                }
            } else {
                matched = true;
            }
            if (!matched) {
                return "Argument '" + key + "' has invalid type '" + json_type_name(val) + "'";
            }
        }

        if (prop.contains("enum") && prop["enum"].is_array()) {
            bool in_enum = false;
            for (const auto& allowed : prop["enum"]) {
                if (val == allowed) {
                    in_enum = true;
                    break;
                }
            }
            if (!in_enum)
                return "Argument '" + key + "' must be one of " + prop["enum"].dump();
        }

        if (val.is_number()) {
            const double d = val.get<double>();
            if (prop.contains("minimum") && prop["minimum"].is_number() && d < prop["minimum"].get<double>())
                return "Argument '" + key + "' must be >= " + prop["minimum"].dump();
            if (prop.contains("maximum") && prop["maximum"].is_number() && d > prop["maximum"].get<double>())
                return "Argument '" + key + "' must be <= " + prop["maximum"].dump();
        }

        if (val.is_string() && prop.contains("minLength") && prop["minLength"].is_number_unsigned()) {
            if (val.get<std::string>().size() < prop["minLength"].get<std::size_t>())
                return "Argument '" + key + "' must not be empty";
        }
    }

    return {};
}

}} // namespace Slic3r::Automation
