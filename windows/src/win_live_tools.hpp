#pragma once

#include "ecu_json.hpp"

#include <cstdint>
#include <initializer_list>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace ecu::live::tools {

using Value = json::Value;
struct Call { std::string id, name, line; };

namespace detail {
using Object = Value::Object;
using Array = Value::Array;

inline constexpr int64_t coordinate_max = (std::numeric_limits<int32_t>::max)();
inline constexpr int scroll_max = 1200;
inline constexpr size_t text_max = 2000;

// Canonical command keys. Deliberately exclude system/window shortcuts,
// function keys, clipboard shortcuts, and arbitrary modifier combinations.
inline constexpr std::string_view keys[] = {
    "return", "escape", "tab", "space", "delete", "forwarddelete",
    "left", "right", "up", "down", "home", "end", "pageup", "pagedown",
    "shift+tab", "shift+left", "shift+right", "shift+up", "shift+down",
    "control+a", "control+left", "control+right", "control+home", "control+end"
};

inline const Value& field(const Value& obj, std::string_view key) {
    static const Value missing;
    const auto* value = obj.get(key);
    return value ? *value : missing;
}

inline std::string str(const Value& obj, std::string_view key) {
    return field(obj, key).as_string_or("");
}

inline bool key_allowed(std::string_view key) {
    for (auto allowed : keys) if (key == allowed) return true;
    return false;
}

inline bool exact_fields(const Value& value, std::initializer_list<std::string_view> required,
                         std::initializer_list<std::string_view> optional = {}) {
    if (!value.is_object()) return false;
    for (auto name : required) if (!value.contains(name)) return false;
    for (const auto& [name, member] : value.as_object()) {
        bool known = false;
        for (auto key : required) if (name == key) known = true;
        for (auto key : optional) if (name == key) known = true;
        if (!known) return false;
    }
    return true;
}

inline bool integer(const Value& args, const char* name, int64_t low, int64_t high, int64_t& out) {
    const auto& value = field(args, name);
    if (!value.is_int()) return false;
    out = value.as_int();
    return out >= low && out <= high;
}

// Ensure text cannot delimit a second command or be truncated by the command
// parser's smart-quote handling. Reject malformed UTF-8 and control characters.
inline bool literal_text(std::string_view text) {
    if (text.empty() || text.size() > text_max) return false;
    for (size_t i = 0; i < text.size();) {
        const auto first = static_cast<unsigned char>(text[i++]);
        uint32_t cp = first;
        size_t continuation = 0;
        uint32_t minimum = 0;
        if (first >= 0xc2 && first <= 0xdf) { cp = first & 0x1f; continuation = 1; minimum = 0x80; }
        else if (first >= 0xe0 && first <= 0xef) { cp = first & 0x0f; continuation = 2; minimum = 0x800; }
        else if (first >= 0xf0 && first <= 0xf4) { cp = first & 0x07; continuation = 3; minimum = 0x10000; }
        else if (first >= 0x80) return false;
        if (continuation > text.size() - i) return false;
        for (size_t n = 0; n < continuation; ++n) {
            const auto c = static_cast<unsigned char>(text[i++]);
            if ((c & 0xc0) != 0x80) return false;
            cp = (cp << 6) | (c & 0x3f);
        }
        if (cp < minimum || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff) ||
            cp < 0x20 || (cp >= 0x7f && cp <= 0x9f) || cp == 0x2028 || cp == 0x2029 ||
            cp == 0x201d) return false;
    }
    return true;
}

inline std::string line_for(std::string_view name, const Value& args) {
    int64_t x = 0, y = 0;
    if (name == "click" || name == "scroll") {
        if (!integer(args, "x", 0, coordinate_max, x) || !integer(args, "y", 0, coordinate_max, y)) return {};
    }
    if (name == "click") {
        if (!exact_fields(args, {"x", "y"}, {"button"})) return {};
        const auto button = args.contains("button") ? str(args, "button") : "left";
        if (button != "left" && button != "right" && button != "middle") return {};
        return "click " + std::to_string(x) + " " + std::to_string(y) + " " + button;
    }
    if (name == "scroll") {
        int64_t dx = 0, dy = 0;
        if (!exact_fields(args, {"x", "y", "dx", "dy"}) ||
            !integer(args, "dx", -scroll_max, scroll_max, dx) ||
            !integer(args, "dy", -scroll_max, scroll_max, dy) || (dx == 0 && dy == 0)) return {};
        return "scroll " + std::to_string(x) + " " + std::to_string(y) + " " +
            std::to_string(dx) + " " + std::to_string(dy);
    }
    if (name == "type") {
        if (!exact_fields(args, {"text"})) return {};
        const auto text = str(args, "text");
        if (!literal_text(text)) return {};
        std::string line = "type \"";
        for (char c : text) {
            if (c == '\\' || c == '"') line.push_back('\\');
            line.push_back(c);
        }
        line.push_back('"');
        return line;
    }
    if (name == "key") {
        if (!exact_fields(args, {"key"})) return {};
        const auto key = str(args, "key");
        if (key_allowed(key)) return "press " + key;
    }
    return {};
}

inline Object schema(bool gemini, Object props, Array required) {
    Object result{{"type", gemini ? "OBJECT" : "object"}, {"properties", std::move(props)},
                  {"required", std::move(required)}};
    if (!gemini) result["additionalProperties"] = false;
    return result;
}

inline Object integer_schema(bool gemini, int64_t low, int64_t high, const char* description) {
    return {{"type", gemini ? "INTEGER" : "integer"}, {"minimum", low}, {"maximum", high},
            {"description", description}};
}

inline Object string_schema(bool gemini, Array allowed) {
    return {{"type", gemini ? "STRING" : "string"}, {"enum", std::move(allowed)}};
}

inline Call gemini_call(const Value& item) {
    Call call{str(item, "id"), str(item, "name"), {}};
    if (!call.id.empty()) call.line = line_for(call.name, field(item, "args"));
    return call;
}

inline Call realtime_call(const Value& item) {
    Call call{str(item, "call_id"), str(item, "name"), {}};
    const auto status = str(item, "status");
    const auto& args = field(item, "arguments");
    if (call.id.empty() || (item.contains("status") && status != "completed") ||
        !args.is_string() || args.as_string().size() > 16384) return call;
    // The duplicate-key-rejecting parser also prevents ambiguous arguments.
    json::MemberSpans spans;
    const auto value = json::parse_settings(args.as_string(), spans);
    if (value) call.line = line_for(call.name, *value);
    return call;
}

inline void reject_multiple(std::vector<Call>& calls) {
    if (calls.size() > 1) for (auto& call : calls) call.line.clear();
}
}  // namespace detail

inline Value declarations(bool gemini) {
    using namespace detail;
    Array declarations;
    auto add = [&](const char* name, const char* description, Object properties, Array required) {
        Object declaration{{"name", name}, {"description", description},
                           {"parameters", schema(gemini, std::move(properties), std::move(required))}};
        if (!gemini) declaration["type"] = "function";
        declarations.emplace_back(std::move(declaration));
    };
    const auto x = integer_schema(gemini, 0, coordinate_max, "X pixel in the latest shared image (left origin)");
    const auto y = integer_schema(gemini, 0, coordinate_max, "Y pixel in the latest shared image (top origin)");
    add("click", "Click one point once in the latest authorized shared image.",
        {{"x", x}, {"y", y}, {"button", string_schema(gemini, {"left", "right", "middle"})}}, {"x", "y"});
    add("type", "Type a single line of literal text into the authorized focused input. Maximum 2000 UTF-8 bytes.",
        {{"text", Object{{"type", gemini ? "STRING" : "string"}, {"minLength", 1},
                         {"maxLength", static_cast<int>(text_max)}}}}, {"text"});
    add("scroll", "Scroll once at a point in the latest authorized shared image.",
        {{"x", x}, {"y", y}, {"dx", integer_schema(gemini, -scroll_max, scroll_max, "Horizontal scroll delta")},
         {"dy", integer_schema(gemini, -scroll_max, scroll_max, "Vertical scroll delta")}}, {"x", "y", "dx", "dy"});
    Array allowed;
    for (auto key : keys) allowed.emplace_back(key);
    add("key", "Press one allowed key or shortcut in the authorized focused input.",
        {{"key", string_schema(gemini, std::move(allowed))}}, {"key"});
    if (gemini) return Array{Object{{"functionDeclarations", std::move(declarations)}}};
    return declarations;
}

inline std::vector<Call> parse(const Value& doc, bool gemini) {
    using namespace detail;
    std::vector<Call> calls;
    if (gemini) {
        const auto& items = field(field(doc, "toolCall"), "functionCalls");
        if (!items.is_array()) return calls;
        for (const auto& item : items.as_array()) calls.push_back(gemini_call(item));
    } else {
        const auto event = str(doc, "type");
        if (event == "response.function_call_arguments.done") {
            calls.push_back(realtime_call(doc));
        } else if (event == "response.output_item.done") {
            const auto& item = field(doc, "item");
            if (str(item, "type") == "function_call") calls.push_back(realtime_call(item));
        } else if (event == "response.done") {
            const auto& response = field(doc, "response");
            if (str(response, "status") != "completed") return calls;
            const auto& items = field(response, "output");
            if (!items.is_array()) return calls;
            for (const auto& item : items.as_array()) {
                if (str(item, "type") == "function_call") calls.push_back(realtime_call(item));
            }
        }
    }
    reject_multiple(calls);
    return calls;
}

inline Value result(bool gemini, const Call& call, bool ok) {
    using namespace detail;
    const bool success = ok && !call.line.empty();
    const Object payload{{"ok", success}};
    if (gemini) {
        Object response{{"name", call.name}, {"response", payload}};
        if (!call.id.empty()) response["id"] = call.id;
        return Object{{"toolResponse", Object{{"functionResponses", Array{std::move(response)}}}}};
    }
    return Object{{"type", "conversation.item.create"}, {"item", Object{
        {"type", "function_call_output"}, {"call_id", call.id}, {"output", json::dump(payload)}}}};
}

}  // namespace ecu::live::tools
