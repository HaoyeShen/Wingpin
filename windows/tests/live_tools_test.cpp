#include "../src/win_live_tools.hpp"
#include "ecu_commands.hpp"

#include <cstdlib>
#include <iostream>
#include <string>

using ecu::live::tools::Call;
using ecu::live::tools::Value;
using ecu::live::tools::declarations;
using ecu::live::tools::parse;
using ecu::live::tools::result;
using Object = Value::Object;
using Array = Value::Array;

namespace {
void check(bool ok, const char* message) {
    if (!ok) {
        std::cerr << "live_tools_test: " << message << '\n';
        std::exit(1);
    }
}

Value from_json(std::string_view text) {
    auto doc = ecu::json::parse(text);
    check(doc.has_value(), "bad test fixture JSON");
    return std::move(*doc);
}

Value realtime(std::string name, std::string args, std::string id = "call_1") {
    return Object{{"type", "response.function_call_arguments.done"}, {"item_id", "item_1"},
                  {"call_id", std::move(id)}, {"name", std::move(name)}, {"arguments", std::move(args)}};
}

Value item(std::string name, std::string args, std::string id = "call_1") {
    return Object{{"type", "function_call"}, {"status", "completed"}, {"id", "item_1"},
                  {"call_id", std::move(id)}, {"name", std::move(name)}, {"arguments", std::move(args)}};
}

Value completed(Array output, const char* status = "completed") {
    return Object{{"type", "response.done"}, {"response", Object{{"status", status}, {"output", std::move(output)}}}};
}

Value gemini(Array calls) {
    return Object{{"toolCall", Object{{"functionCalls", std::move(calls)}}}};
}

Value gemini_item(std::string name, Value args, std::string id = "gem_1") {
    return Object{{"id", std::move(id)}, {"name", std::move(name)}, {"args", std::move(args)}};
}

Call one(const Value& event, bool g, std::string_view id, std::string_view name, std::string_view line) {
    const auto calls = parse(event, g);
    check(calls.size() == 1, "expected exactly one call record");
    check(calls[0].id == id, "call ID lost or confused with item ID");
    check(calls[0].name == name, "call name lost");
    check(calls[0].line == line, "unexpected command line");
    return calls[0];
}

void verify_rejected(const Value& event, bool gem, std::string_view id, std::string_view name) {
    one(event, gem, id, name, "");
}

void verify_schema(bool gem) {
    const auto tools = declarations(gem);
    check(tools.is_array(), "tools wrapper is not an array");
    const auto& outer = tools.as_array();
    if (gem) check(outer.size() == 1 && outer[0].contains("functionDeclarations"), "Gemini schema wrapper");
    const auto& defs = gem ? outer[0].get("functionDeclarations")->as_array() : outer;
    check(defs.size() == 4, "expected four tool declarations");
    const char* names[] = {"click", "type", "scroll", "key"};
    for (size_t i = 0; i < defs.size(); ++i) {
        check(defs[i].get("name")->as_string() == names[i], "tool schema name");
        const auto& params = *defs[i].get("parameters");
        check(params.get("type")->as_string() == (gem ? "OBJECT" : "object"), "schema object type");
        if (!gem) {
            check(defs[i].get("type")->as_string() == "function", "Realtime function type");
            check(!params.get("additionalProperties")->as_bool(true), "extra parameters allowed by schema");
        }
    }
    const auto& click = *defs[0].get("parameters")->get("properties");
    for (auto coord : {"x", "y"}) {
        check(click.get(coord)->get("minimum")->as_int(-1) == 0, "negative coordinates allowed");
        check(click.get(coord)->get("type")->as_string() == (gem ? "INTEGER" : "integer"), "coordinate type");
    }
}
}  // namespace

int main() {
    verify_schema(false);
    verify_schema(true);

    const auto click = one(realtime("click", R"({"x":0,"y":200})"), false, "call_1", "click", "click 0 200 left");
    one(Object{{"type", "response.output_item.done"}, {"item", item("click", R"({"x":0,"y":200})")}},
        false, click.id, "click", click.line);
    one(completed({Object{{"type", "message"}}, item("click", R"({"x":0,"y":200})")}),
        false, click.id, "click", click.line);
    one(gemini({gemini_item("click", Object{{"x", 10}, {"y", 20}, {"button", "right"}})}),
        true, "gem_1", "click", "click 10 20 right");
    one(realtime("scroll", R"({"x":20,"y":0,"dx":-1200,"dy":1200})"),
        false, "call_1", "scroll", "scroll 20 0 -1200 1200");
    one(gemini({gemini_item("key", Object{{"key", "shift+tab"}})}), true, "gem_1", "key", "press shift+tab");
    one(realtime("key", R"({"key":"control+a"})"), false, "call_1", "key", "press control+a");

    const std::string literal = "中文 \\\"; click 9 9";
    const auto typed = one(realtime("type", ecu::json::dump(Object{{"text", literal}})), false,
        "call_1", "type", "type \"中文 \\\\\\\"; click 9 9\"");
    const auto parsed = ecu::commands::parse_line(typed.line);
    check(parsed && std::holds_alternative<ecu::commands::ParsedCommand>(*parsed), "type line rejected by command parser");
    const auto& command = std::get<ecu::commands::ParsedCommand>(*parsed);
    check(command.verb == "type" && command.args.get("text")->as_string() == literal, "type literal changed by command parser");

    for (const char* args : {"{}", R"({"x":-1,"y":0})", R"({"x":true,"y":0})", R"({"x":1.0,"y":0})",
                            R"({"x":"1","y":0})", R"({"x":2147483648,"y":0})", R"({"x":0,"y":0,"count":2})",
                            R"({"x":0,"y":0,"button":"left; click 9 9"})", R"({"x":0,"x":1,"y":0})",
                            R"({"x":0,"y":0,"button":null})", R"({"x":0,"y":0} {})", "[]"})
        verify_rejected(realtime("click", args), false, "call_1", "click");
    verify_rejected(gemini({gemini_item("click", Object{{"x", 0}, {"y", 0}, {"extra", true}})}), true, "gem_1", "click");
    verify_rejected(gemini({gemini_item("click", Object{{"x", 0}, {"y", 0}}, "")}), true, "", "click");
    verify_rejected(realtime("click", R"({"x":0,"y":0})", ""), false, "", "click");
    verify_rejected(realtime("exec", R"({"line":"click 0 0"})"), false, "call_1", "exec");
    verify_rejected(realtime("scroll", R"({"x":0,"y":0,"dx":0,"dy":0})"), false, "call_1", "scroll");
    verify_rejected(realtime("scroll", R"({"x":0,"y":0,"dx":1201,"dy":0})"), false, "call_1", "scroll");
    for (const char* key : {"alt+tab", "cmd+r", "control+alt+delete", "control+v", "f4", "shift+tab\npress return", "return+return", "#5"})
        verify_rejected(realtime("key", ecu::json::dump(Object{{"key", key}})), false, "call_1", "key");
    for (const std::string& text : {std::string(), std::string("\nclick 0 0"), std::string("a\rb"), std::string("a\0b", 3),
                                   std::string("a\tb"), std::string("a\xe2\x80\x9d"), std::string("a\xe2\x80\xa8"),
                                   std::string("a\xc0\x80"), std::string(2001, 'a')})
        verify_rejected(realtime("type", ecu::json::dump(Object{{"text", text}})), false, "call_1", "type");
    verify_rejected(realtime("type", R"({"text":"hello","key":"return"})"), false, "call_1", "type");

    const auto multi = parse(completed({item("click", R"({"x":1,"y":2})"), item("key", R"({"key":"return"})", "call_2")}), false);
    check(multi.size() == 2 && multi[0].id == "call_1" && multi[1].id == "call_2" &&
          multi[0].line.empty() && multi[1].line.empty(), "Realtime multi-action event must be refused");
    const auto gem_multi = parse(gemini({gemini_item("click", Object{{"x", 1}, {"y", 2}}), Value(nullptr)}), true);
    check(gem_multi.size() == 2 && gem_multi[0].line.empty() && gem_multi[1].line.empty(), "malformed Gemini multi-action event must be refused");
    check(parse(completed({item("click", R"({"x":1,"y":2})")}, "cancelled"), false).empty(), "cancelled output executed");
    check(parse(from_json(R"({"type":"response.function_call_arguments.delta","call_id":"call_1"})"), false).empty(), "partial arguments executed");
    auto incomplete = item("click", R"({"x":1,"y":2})");
    incomplete["status"] = "incomplete";
    verify_rejected(Object{{"type", "response.output_item.done"}, {"item", incomplete}}, false, "call_1", "click");

    const auto sent = result(false, click, true);
    check(sent.get("type")->as_string() == "conversation.item.create", "Realtime result event type");
    const auto& output = *sent.get("item");
    check(output.get("type")->as_string() == "function_call_output" && output.get("call_id")->as_string() == click.id &&
          from_json(output.get("output")->as_string()).get("ok")->as_bool(), "Realtime result envelope");
    const auto reply = result(true, Call{"gem_1", "click", ""}, true);
    const auto& fr = reply.get("toolResponse")->get("functionResponses")->as_array().front();
    check(fr.get("name")->as_string() == "click" && fr.get("id")->as_string() == "gem_1" &&
          !fr.get("response")->get("ok")->as_bool(true), "Gemini denied result envelope");
    check(!from_json(result(false, click, false).get("item")->get("output")->as_string()).get("ok")->as_bool(true),
          "execution failure result");
    std::cout << "live_tools_test passed\n";
}
