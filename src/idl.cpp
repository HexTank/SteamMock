#include "bridge/idl.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdio>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace steammock
{
namespace
{

// ---------------------------------------------------------------------------
//  The type table.
// ---------------------------------------------------------------------------
//  Adding a kind of parameter means adding a row here and nothing else: the
//  generator writes one function per IDL entry and these are the only places a
//  type name is turned into C++.

struct TypeInfo
{
    const char* idl;
    const char* cpp;
    const char* arg_helper;
    const char* return_default;
    const char* reply_expr;
    const char* out_expr;
};

constexpr TypeInfo kTypes[] = {
    {"bool", "bool", "arg_bool", "false", "steammock::reply_bool(reply)",
     "static_cast<bool>(steammock::as_bool(*value))"},
    {"int8", "std::int8_t", "arg_int", "0", "static_cast<std::int8_t>(steammock::reply_int(reply))",
     "static_cast<std::int8_t>(steammock::as_int64(*value))"},
    {"uint8", "std::uint8_t", "arg_uint", "0",
     "static_cast<std::uint8_t>(steammock::reply_uint(reply))",
     "static_cast<std::uint8_t>(steammock::as_uint64(*value))"},
    {"int16", "std::int16_t", "arg_int", "0",
     "static_cast<std::int16_t>(steammock::reply_int(reply))",
     "static_cast<std::int16_t>(steammock::as_int64(*value))"},
    {"int32", "std::int32_t", "arg_int", "0",
     "static_cast<std::int32_t>(steammock::reply_int(reply))",
     "static_cast<std::int32_t>(steammock::as_int64(*value))"},
    {"uint32", "std::uint32_t", "arg_uint", "0",
     "static_cast<std::uint32_t>(steammock::reply_uint(reply))",
     "static_cast<std::uint32_t>(steammock::as_uint64(*value))"},
    // A port number is a uint16 in the real headers and stays one here: read as
    // a wider type it would carry whatever the caller left in the top half.
    {"uint16", "std::uint16_t", "arg_uint", "0",
     "static_cast<std::uint16_t>(steammock::reply_uint(reply))",
     "static_cast<std::uint16_t>(steammock::as_uint64(*value))"},
    {"int64", "std::int64_t", "arg_int", "0", "steammock::reply_int(reply)",
     "steammock::as_int64(*value)"},
    {"uint64", "std::uint64_t", "arg_uint", "0", "steammock::reply_uint(reply)",
     "steammock::as_uint64(*value)"},
    // An address, which is what a `void *` and an SDK's `intptr_t` both are. Two
    // kinds rather than one because an address has no sign, and a signed one that
    // carried the top bit set would come back as the number below zero.
    {"intptr", "std::intptr_t", "arg_int", "0",
     "static_cast<std::intptr_t>(steammock::reply_int(reply))",
     "static_cast<std::intptr_t>(steammock::as_int64(*value))"},
    {"uintptr", "std::uintptr_t", "arg_uint", "0",
     "static_cast<std::uintptr_t>(steammock::reply_uint(reply))",
     "static_cast<std::uintptr_t>(steammock::as_uint64(*value))"},
    {"float", "float", "arg_real", "0.0f", "static_cast<float>(steammock::reply_real(reply))",
     "static_cast<float>(steammock::as_double(*value))"},
    {"double", "double", "arg_real", "0.0", "steammock::reply_real(reply)",
     "steammock::as_double(*value)"},
    // An SDK enum is a four-byte integer under a name its own header gave it, and
    // a flat trampoline cannot name that type from the surface alone. It travels
    // as the integer it already is on the ABI - which is what the caller is
    // passing - while a *slot* keeps the name, because a vtable entry is a C++
    // declaration and has to spell the type it overrides.
    {"enum", "std::int32_t", "arg_int", "0",
     "static_cast<std::int32_t>(steammock::reply_int(reply))",
     "static_cast<std::int32_t>(steammock::as_int64(*value))"},
    // A returned string is copied by the stub before the reply dies with the
    // call, so the game gets its own text (see bridge/call.hpp).
    {"cstring", "const char*", "arg_cstring", "kEmptyString",
     "steammock::reply_cstring(reply, kEmptyString)", nullptr},
    {"opaque_ptr", "void*", "arg_pointer", "nullptr", "steammock::reply_pointer(reply)", nullptr},
};

const TypeInfo* find_type(const std::string& name) noexcept
{
    for (const TypeInfo& type : kTypes)
    {
        if (name == type.idl)
        {
            return &type;
        }
    }
    return nullptr;
}

// The stub's own exports, which are not Steam API calls: they exist so the
// harness can be asked which build is loaded and whether it reached a backend.
const char* const kDiagnosticExports[] = {"SteamMock_SessionId", "SteamMock_Stats",
                                          "SteamMock_Version"};
constexpr std::size_t kDiagnosticExportCount = std::size(kDiagnosticExports);

constexpr const char* kGeneratedNote = "//  GENERATED FILE - do not edit by hand.";
constexpr const char* kRegenerate = "//  Regenerate: steammock_codegen";
constexpr const char* kRegenerateDef = "; Regenerate: steammock_codegen";

std::string joined(const std::vector<std::string>& lines)
{
    std::string text;
    for (std::size_t index = 0; index < lines.size(); ++index)
    {
        if (index != 0u)
        {
            text += "\n";
        }
        text += lines[index];
    }
    return text;
}

// A C++ string literal for `text`. Escapes backslash and quote, and writes any
// other byte outside printable ASCII as a three-digit octal escape - not \xNN,
// which in C++ swallows as many hex digits as follow it.
std::string cpp_string_literal(const std::string& text)
{
    std::string out = "\"";
    for (const char ch : text)
    {
        const unsigned char byte = static_cast<unsigned char>(ch);
        if (ch == '\\' || ch == '"')
        {
            out += '\\';
            out += ch;
        }
        else if (byte < 0x20u || byte >= 0x7Fu)
        {
            char escape[8] = {};
            std::snprintf(escape, sizeof(escape), "\\%03o", static_cast<unsigned>(byte));
            out += escape;
        }
        else
        {
            out += ch;
        }
    }
    out += '"';
    return out;
}

std::string signature(const IdlCall& call)
{
    std::string params;
    for (const IdlParam& param : call.params)
    {
        if (!params.empty())
        {
            params += ", ";
        }
        params += find_type(param.type)->cpp;
        if (param.out)
        {
            params += "*";
        }
        params += " ";
        params += param.name;
    }
    // A parameterless function is spelled (void) so the C prototype is explicit.
    if (params.empty())
    {
        params = "void";
    }
    const std::string returns = call.returns == "void" ? "void" : find_type(call.returns)->cpp;
    return returns + " STEAMMOCK_CALL " + call.name + "(" + params + ")";
}

// A flat accessor is named after one interface version: `SteamAPI_SteamUser_v023`
// asks for `SteamUser023`. The name alone is not quite enough for the game-server
// variants - `SteamAPI_SteamGameServerUGC_v015` names `ISteamUGC`'s 015 layout - so
// the layouts in hand are what turns the name into the string the object is for.
std::string flat_accessor_version(const std::string& name, const Interfaces& interfaces)
{
    const std::string prefix = "SteamAPI_";
    if (name.rfind(prefix, 0) != 0)
    {
        return std::string();
    }
    const std::size_t version_at = name.rfind("_v");
    if (version_at == std::string::npos || version_at < prefix.size())
    {
        return std::string();
    }
    const std::string suffix = name.substr(version_at + 2);
    if (suffix.size() != 3u ||
        !std::all_of(suffix.begin(), suffix.end(),
                     [](char ch)
                     { return std::isdigit(static_cast<unsigned char>(ch)) != 0; }))
    {
        return std::string();
    }
    const std::string accessor = name.substr(prefix.size(), version_at - prefix.size());
    std::vector<std::string> candidates{"I" + accessor};
    const std::string game_server = "SteamGameServer";
    if (accessor.rfind(game_server, 0) == 0)
    {
        const std::string tail = accessor.substr(game_server.size());
        if (!tail.empty())
        {
            candidates.push_back("ISteam" + tail);
        }
    }
    for (const InterfaceVersion& version : interfaces.versions())
    {
        if (std::find(candidates.begin(), candidates.end(), version.name) == candidates.end())
        {
            continue;
        }
        if (version.version.size() >= suffix.size() &&
            version.version.compare(version.version.size() - suffix.size(), suffix.size(), suffix) ==
                0)
        {
            return version.version;
        }
    }
    return std::string();
}

// The body of one trampoline: build the arguments, ask, fall back.
void render_body(const IdlCall& call, std::vector<std::string>& out,
                 const std::string& flat_version)
{
    const bool returns_void = call.returns == "void";

    // `result` is the natural name for what a trampoline returns, and some SDK
    // calls name an out parameter exactly that (`GetLocalPingLocation` does), so
    // the local moves along until the declaration is the only thing with it.
    std::string result_name = "result";
    for (;;)
    {
        bool taken = false;
        for (const IdlParam& param : call.params)
        {
            taken = taken || param.name == result_name;
        }
        if (!taken)
        {
            break;
        }
        result_name += "_";
    }

    if (!returns_void)
    {
        out.push_back(std::string("    ") + find_type(call.returns)->cpp + " " + result_name +
                      " = " + find_type(call.returns)->return_default + ";");
    }
    out.push_back("    try {");

    if (!call.hook.empty())
    {
        // A trampoline that has to do something a forward cannot: the calls that
        // remember what a game registered, and the pump that hands it what the
        // backend sent. Recording happens before the forward, so an answer that
        // carries an event of its own arrives with somewhere for it to go.
        if (call.hook == "register_callback")
        {
            out.push_back("        steammock::callback_registered(" + call.params[0].name + ", " +
                          call.params[1].name + ");");
        }
        else if (call.hook == "unregister_callback")
        {
            out.push_back("        steammock::callback_unregistered(" + call.params[0].name + ");");
        }
        else if (call.hook == "register_call_result")
        {
            out.push_back("        steammock::call_result_registered(" + call.params[0].name +
                          ", " + call.params[1].name + ");");
        }
        else if (call.hook == "unregister_call_result")
        {
            out.push_back("        steammock::call_result_unregistered(" + call.params[0].name +
                          ", " + call.params[1].name + ");");
        }
        else if (call.hook == "deliver_events")
        {
            out.push_back("        steammock::deliver_events();");
        }
    }

    if (call.fallback == "context")
    {
        // The SDK's lazy accessor is the stub's to answer, and it does its own
        // reporting: the game calls this once per use of an interface, and the
        // SDK's cache is what makes that cheap. Forwarding every one of those to
        // the backend would put thousands of records a second in the transcript
        // for a game that polls - Spacewar's own loop asked 26,228 times in
        // fourteen seconds - so the call reaches the backend from the initialiser
        // inside, once, and nowhere else.
        out.push_back(std::string("        ") + result_name + " = steammock::context_init(" +
                      call.params[0].name + ", \"" + call.name + "\");");
        out.push_back("    } catch (...) {");
        out.push_back("        // Never let an exception cross into the game.");
        out.push_back("    }");
        out.push_back("    return " + result_name + ";");
        return;
    }

    out.push_back("        steammock::Json args = steammock::Json::object();");
    for (const IdlParam& param : call.params)
    {
        const TypeInfo& type = *find_type(param.type);
        if (param.out)
        {
            // Send what the caller passed in, so the backend can see the current
            // value; a null pointer is reported as null and never dereferenced.
            out.push_back("        args[\"" + param.name + "\"] = " + param.name + " != nullptr");
            out.push_back(std::string("                                  ? steammock::") +
                          type.arg_helper + "(static_cast<" + type.cpp + ">(*" + param.name + "))");
            out.push_back("                                  : steammock::Json();");
        }
        else if (std::string(param.type) == "cstring")
        {
            out.push_back("        args[\"" + param.name + "\"] = steammock::arg_cstring(" +
                          param.name + ");");
        }
        else
        {
            out.push_back(std::string("        args[\"") + param.name +
                          "\"] = steammock::" + type.arg_helper + "(" + param.name + ");");
        }
    }
    out.push_back("");
    out.push_back("        steammock::Json reply;");
    const std::string invoke = "steammock::invoke(\"" + call.name + "\", args, reply)";

    bool has_out = false;
    for (const IdlParam& param : call.params)
    {
        has_out = has_out || param.out;
    }

    if (returns_void && !has_out)
    {
        out.push_back("        (void)" + invoke + ";");
    }
    else
    {
        out.push_back("        if (" + invoke + ") {");
        for (const IdlParam& param : call.params)
        {
            if (!param.out)
            {
                continue;
            }
            out.push_back("            if (" + param.name + " != nullptr) {");
            out.push_back(std::string("                const steammock::Json* value = "
                                      "steammock::reply_out(reply, \"") +
                          param.name + "\");");
            out.push_back("                if (value != nullptr && !value->is_null()) {");
            out.push_back(std::string("                    *") + param.name + " = " +
                          find_type(param.type)->out_expr + ";");
            out.push_back("                }");
            out.push_back("            }");
        }
        if (!returns_void)
        {
            out.push_back(
                "            " + result_name + " = " +
                std::string(find_type(call.returns)->reply_expr) + ";");
        }
        out.push_back("        }");
    }
    if (!call.fallback.empty())
    {
        // Asked for something this stub can answer itself. A factory call is
        // asked of the backend first, because a scenario may want to name the
        // object or to answer for a version string we have no layout for; the
        // lazy accessor is answered here, and tells the backend when it does.
        out.push_back("        if (" + result_name + " == nullptr) {");
        if (call.fallback == "interface")
        {
            // The user handle this interface is asked for under, when the call names
            // one: the game-server half of an interface has a handle of its own, and at
            // the hand-out that is the only thing that can say which end is asking.
            std::string fallback_user = "0";
            for (const auto& param : call.params)
            {
                if (param.name == "hSteamUser" || param.name == "hSteamuser")
                {
                    fallback_user = param.name;
                }
            }
            out.push_back(std::string("            ") + result_name +
                          " = steammock::interface_object(" + call.fallback_param + ", " +
                          fallback_user + ");");
        }
        else
        {
            out.push_back(std::string("            ") + result_name +
                          " = steammock::context_init(" + call.params[0].name + ", \"" +
                          call.name + "\");");
        }
        out.push_back("        }");
    }
    else if (!flat_version.empty())
    {
        // A flat accessor names the version it wants, so a backend that has no opinion
        // still hands the game an object whose vtable is ours.
        out.push_back("        if (" + result_name + " == nullptr) {");
        out.push_back(std::string("            ") + result_name +
                      " = steammock::interface_object(\"" + flat_version + "\", 0);");
        out.push_back("        }");
    }
    out.push_back("    } catch (...) {");
    out.push_back("        // Never let an exception cross into the game.");
    out.push_back("    }");
    if (!returns_void)
    {
        out.push_back("    return " + result_name + ";");
    }
}

// ---------------------------------------------------------------------------
//  What the mock decides, as opposed to what it copies from the SDK
// ---------------------------------------------------------------------------
//  A surface read out of an SDK says what exists: a name, a return type, the
//  parameters. It cannot say what a *mock* does with any of them, and it should
//  not be asked to - those are this harness's own decisions, and they live here,
//  once, keyed by the name the SDK gave the call.
//
//  There are two of them. A handful of calls are not forwarded at all: the two
//  that drain the queue a game's own pump asks for, and the four that remember
//  what a game registered. And four calls hand back an object of this stub's
//  making rather than an answer from the backend - the factories, which are given
//  the version string a game asked for, and the SDK's lazy initialiser, which is
//  given a blob of its own.

std::string hook_for(const std::string& name)
{
    if (name == "SteamAPI_RunCallbacks" || name == "SteamGameServer_RunCallbacks")
    {
        return "deliver_events";
    }
    if (name == "SteamAPI_RegisterCallback")
    {
        return "register_callback";
    }
    if (name == "SteamAPI_UnregisterCallback")
    {
        return "unregister_callback";
    }
    if (name == "SteamAPI_RegisterCallResult")
    {
        return "register_call_result";
    }
    if (name == "SteamAPI_UnregisterCallResult")
    {
        return "unregister_call_result";
    }
    return std::string();
}

// The types each hook's own helper takes, in order, with the spelling a surface uses for
// them. The renderer hands the declaration's parameters over by position, so this is what
// the declaration has to match: callback_registered(void*, std::int32_t),
// callback_unregistered(void*), call_result_registered(void*, std::uint64_t),
// call_result_unregistered(void*, std::uint64_t) and deliver_events(), all in
// bridge/synth.hpp.
//
// Both call-result calls take the object and the handle in every SDK read here - 1.39,
// 1.41 and 1.46 all declare SteamAPI_UnregisterCallResult that way, which is where the
// surface's own spelling comes from.
std::vector<const char*> hook_parameter_types(const std::string& hook)
{
    if (hook == "register_callback")
    {
        return {"opaque_ptr", "int32"};
    }
    if (hook == "unregister_callback")
    {
        return {"opaque_ptr"};
    }
    if (hook == "register_call_result" || hook == "unregister_call_result")
    {
        return {"opaque_ptr", "uint64"};
    }
    return {}; // deliver_events takes nothing
}

std::string fallback_for(const std::string& name)
{
    if (name == "SteamInternal_CreateInterface" ||
        name == "SteamInternal_FindOrCreateUserInterface" ||
        name == "SteamInternal_FindOrCreateGameServerInterface")
    {
        return "interface";
    }
    if (name == "SteamInternal_ContextInit")
    {
        return "context";
    }
    return std::string();
}

std::vector<std::string> generated_header(const Idl& idl, const char* regenerate, const char* open,
                                          const char* close)
{
    return {open,
            kGeneratedNote,
            "//",
            std::string("//  Source:   gen/steam_api_surface.json (surface '") + idl.surface() +
                "', " + std::to_string(idl.calls().size()) + " calls)",
            regenerate,
            close};
}

} // namespace

// Whether a name can be written where this file writes names: as a C++ identifier
// (`kParams_<name>` in the surface table), as an export in the .def, and inside the string
// literals a call travels under (`steammock::invoke("<name>", ...)`, `context_init(...,
// "<name>")`). An identifier is all three at once, so requiring one is what makes the
// escaping elsewhere unnecessary rather than merely absent - a name with a quote, a
// backslash or a space used to be written out raw, and the compiler's complaint about the
// generated file was the only sign that the surface was the problem.
//
// The layouts reader applies the same rule to the names it writes (see src/interfaces.cpp), which
// is why this is declared in bridge/idl.hpp and not a helper private to this file: one name, one
// rule.
bool is_identifier(const std::string& name) noexcept
{
    if (name.empty())
    {
        return false;
    }
    for (std::size_t index = 0; index < name.size(); ++index)
    {
        const char ch = name[index];
        const bool word = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                          (ch >= '0' && ch <= '9') || ch == '_';
        if (!word || (index == 0u && ch >= '0' && ch <= '9'))
        {
            return false;
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
//  The IDL
// ---------------------------------------------------------------------------

bool Idl::from_json(const Json& document, Idl& out, std::string& error)
{
    if (!document.is_object())
    {
        error = "the IDL has to be a JSON object";
        return false;
    }
    const Json* calls_json = json_member(document, "calls");
    if (calls_json == nullptr || !calls_json->is_array())
    {
        error = "the IDL needs a 'calls' array";
        return false;
    }

    Idl parsed;
    // Which names have been read already: a surface is hundreds of calls, and comparing
    // every new one against every earlier one is a scan of the whole file per entry.
    std::set<std::string> seen;
    // Which API this is: the name of the surface it was read from - the SDK's own
    // version, or whatever a hand-written one calls itself.
    if (const Json* surface = json_member(document, "surface"); surface != nullptr)
    {
        // Same as `dir` and `params` below: present and the wrong type is a file written
        // wrongly, not a file that did not say. A non-string one used to be dropped, and the
        // only complaint left was the "a surface with calls needs a 'surface' name" check
        // further down - which names a different mistake.
        if (!surface->is_string())
        {
            error = "'surface' has to name the API this was read from";
            return false;
        }
        parsed._surface = as_string(*surface);
    }

    for (const Json& entry : *calls_json)
    {
        if (!entry.is_object())
        {
            error = "every call has to be a JSON object";
            return false;
        }
        const Json* name = json_member(entry, "name");
        if (name == nullptr || !name->is_string() || as_string(*name).empty())
        {
            error = "every call needs a 'name'";
            return false;
        }

        IdlCall call;
        call.name = as_string(*name);
        if (!is_identifier(call.name))
        {
            // Only "not empty" used to be checked, and the name is written as a C++
            // identifier, an export name and a string literal - so anything else produced a
            // generated file that does not compile, with the complaint pointing at the
            // generated file rather than at the surface.
            error = "'" + call.name +
                    "' cannot be a call name: letters, digits and "
                    "underscores only, and not starting with a digit";
            return false;
        }
        if (!seen.insert(call.name).second)
        {
            error = call.name + " appears twice";
            return false;
        }

        if (const Json* returns = json_member(entry, "returns"); returns != nullptr)
        {
            if (!returns->is_string())
            {
                error = call.name + ": 'returns' has to be a type name";
                return false;
            }
            call.returns = as_string(*returns);
        }
        if (call.returns != "void" && find_type(call.returns) == nullptr)
        {
            error = call.name + ": unknown return type '" + call.returns + "'";
            return false;
        }

        if (const Json* params = json_member(entry, "params"); params != nullptr)
        {
            // Present but not a list is a declaration written wrongly, and the two ways it
            // was read before were both silent: a `params` that is not an array was skipped,
            // which generates a signature with no arguments at all.
            if (!params->is_array())
            {
                error = call.name + ": 'params' has to be a list of parameters";
                return false;
            }
            for (const Json& entry_param : *params)
            {
                if (!entry_param.is_object())
                {
                    error = call.name + ": every parameter has to be a JSON object";
                    return false;
                }
                IdlParam param;
                const Json* param_name = json_member(entry_param, "name");
                if (param_name == nullptr || !param_name->is_string() ||
                    as_string(*param_name).empty())
                {
                    error = call.name + ": every parameter needs a 'name'";
                    return false;
                }
                param.name = as_string(*param_name);
                if (!is_identifier(param.name))
                {
                    // The same reason a call name has to be one: a parameter's name is the
                    // C++ parameter and the key in `args["<name>"]`.
                    error = call.name + ": '" + param.name +
                            "' cannot be a parameter name: letters, digits and underscores "
                            "only, and not starting with a digit";
                    return false;
                }

                const Json* param_type = json_member(entry_param, "type");
                if (param_type == nullptr || !param_type->is_string() ||
                    find_type(as_string(*param_type)) == nullptr)
                {
                    error =
                        call.name + "." + param.name + ": unknown type '" +
                        (param_type != nullptr && param_type->is_string() ? as_string(*param_type)
                                                                          : std::string()) +
                        "'";
                    return false;
                }
                param.type = as_string(*param_type);

                std::string direction = "in";
                if (const Json* dir = json_member(entry_param, "dir"); dir != nullptr)
                {
                    // Present but not a string is not "no direction": it is a declaration
                    // written wrongly, and reading it as `in` silently is how a row that
                    // meant `out` becomes a call whose result nobody ever writes back.
                    if (!dir->is_string())
                    {
                        error = call.name + "." + param.name + ": 'dir' has to be a string";
                        return false;
                    }
                    direction = as_string(*dir);
                }
                if (direction != "in" && direction != "out")
                {
                    error = call.name + "." + param.name + ": dir must be 'in' or 'out'";
                    return false;
                }
                param.out = direction == "out";
                if (param.out && (param.type == "cstring" || param.type == "opaque_ptr"))
                {
                    error = call.name + "." + param.name + ": out parameters of type '" +
                            param.type +
                            "' need a length or an owned buffer - add a dedicated kind when you "
                            "need one";
                    return false;
                }
                call.params.push_back(std::move(param));
            }
        }
        // The mock's own decisions, made here rather than read out of the file -
        // see the comment above `hook_for`. A document that still spells them is
        // one written before they were the generator's: accepted while it agrees,
        // which is what shows the rules reproduce what it said, and refused the
        // moment it does not.
        call.hook = hook_for(call.name);
        call.fallback = fallback_for(call.name);
        if (const Json* hook = json_member(entry, "hook"); hook != nullptr)
        {
            const std::string written = hook->is_string() ? as_string(*hook) : std::string();
            if (written != call.hook)
            {
                error = call.name + ": 'hook' is the generator's decision now (hook_for), and " +
                        "this says '" + written + "' where the rule says '" + call.hook + "'";
                return false;
            }
        }
        if (const Json* fallback = json_member(entry, "fallback"); fallback != nullptr)
        {
            const std::string written =
                fallback->is_string() ? as_string(*fallback) : std::string();
            if (written != call.fallback)
            {
                error = call.name +
                        ": 'fallback' is the generator's decision now (fallback_for), "
                        "and this says '" +
                        written + "' where the rule says '" + call.fallback + "'";
                return false;
            }
        }

        // A hook is spelled with the parameters it needs, and the renderer indexes
        // them by position and hands them to helpers with fixed signatures -
        // callback_registered(void*, std::int32_t), call_result_registered(void*,
        // std::uint64_t) and their two opposites - so the count is not enough: a call the
        // rule hooks whose declaration has the right number of arguments of the wrong types
        // was accepted and generated code that does not compile, or worse, one that
        // compiles after an implicit conversion nobody meant.
        if (!call.hook.empty())
        {
            const std::vector<const char*> wanted = hook_parameter_types(call.hook);
            if (call.params.size() < wanted.size())
            {
                error = call.name + ": the '" + call.hook + "' hook reads " +
                        std::to_string(wanted.size()) + " parameter(s) and this takes " +
                        std::to_string(call.params.size());
                return false;
            }
            for (std::size_t index = 0; index < wanted.size(); ++index)
            {
                if (call.params[index].type != wanted[index])
                {
                    error = call.name + ": the '" + call.hook + "' hook takes " + wanted[index] +
                            " as parameter " + std::to_string(index + 1u) +
                            ", and this declares '" + call.params[index].type + "'";
                    return false;
                }
            }
        }
        // The calls that can answer themselves: a factory is handed the version
        // string a game wants an interface for - the only such string among its
        // arguments, wherever it sits - and the lazy accessor is handed the SDK's
        // own blob and nothing else. Both are this stub's to answer (see
        // bridge/synth.hpp), so a declaration that no longer fits is refused.
        if (!call.fallback.empty())
        {
            const bool factory = call.fallback == "interface";
            const IdlParam* version = nullptr;
            for (const IdlParam& param : call.params)
            {
                if (param.type == "cstring" && !param.out)
                {
                    // A factory is handed the version string a game wants an interface for,
                    // and `version` is what the renderer passes to interface_object - so two
                    // candidates are not a choice to make here. It used to keep the last one
                    // silently, which hands the wrong version string to the world for every
                    // call a game makes through that object.
                    if (version != nullptr)
                    {
                        error = call.name + ": a factory takes one version string, and this "
                                            "declares more than one";
                        return false;
                    }
                    version = &param;
                }
            }
            const bool shape_is_right =
                factory ? version != nullptr
                        : call.params.size() == 1u && call.params[0].type == "opaque_ptr";
            if (call.returns != "opaque_ptr" || !shape_is_right)
            {
                error = call.name + ": the '" + call.fallback +
                        "' rule (fallback_for) answers this one itself, and it returns '" +
                        call.returns + "' with " + std::to_string(call.params.size()) +
                        " parameter(s): it needs an opaque_ptr back and, for a factory, the "
                        "version string among its arguments";
                return false;
            }
            if (version != nullptr)
            {
                call.fallback_param = version->name;
            }
        }
        parsed._calls.push_back(std::move(call));
    }

    // A surface with calls and no name is a file nobody could review: the table
    // travels into the stub and out of --list-api, and "?" there says nothing
    // about which API this build exports.
    if (!parsed._calls.empty() && parsed._surface == "?")
    {
        error = "a surface with calls needs a 'surface' name - which SDK it was read from";
        return false;
    }
    std::sort(parsed._calls.begin(), parsed._calls.end(),
              [](const IdlCall& left, const IdlCall& right)
              { return left.name < right.name; });
    out = std::move(parsed);
    return true;
}

bool Idl::load_file(const std::string& path, Idl& out, std::string& error)
{
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (file == nullptr)
    {
        error = "cannot read " + path;
        return false;
    }
    std::string text;
    char buffer[4096];
    std::size_t got = 0;
    while ((got = std::fread(buffer, 1, sizeof(buffer), file)) > 0)
    {
        text.append(buffer, got);
    }
    std::fclose(file);

    Json document;
    if (!parse(text, document))
    {
        error = path + " is not valid JSON";
        return false;
    }
    return from_json(document, out, error);
}

// ---------------------------------------------------------------------------
//  The generated files
// ---------------------------------------------------------------------------

std::string render_api_stub(const Idl& idl, const Interfaces& interfaces)
{
    bool needs_synth = false;
    bool needs_empty_string = false;
    for (const IdlCall& call : idl.calls())
    {
        // synth.hpp is where every helper this file reaches for that is not in call.hpp
        // is declared: context_init and interface_object for the calls that answer
        // themselves, and the whole callback registry - deliver_events, the register
        // and unregister calls, the two call-result ones - for the calls that are hooks.
        // This used to be `fallback == "interface"` alone, so a surface whose calls use
        // the context fallback, or only hooks, generated a stub that does not compile -
        // and the surface read here is not the only one this is built from (see
        // tools/steamworks_sdk_import.py).
        const bool flat_accessor =
            call.params.empty() && call.returns == "opaque_ptr" &&
            !flat_accessor_version(call.name, interfaces).empty();
        needs_synth = needs_synth || !call.fallback.empty() || !call.hook.empty() || flat_accessor;
        // A string a call *returns* is what reaches for the empty text: it is the value a
        // game reads when nobody answered (`reply_cstring(reply, kEmptyString)`). A string
        // it takes goes through arg_cstring and never reads the constant - and an unused
        // constant is a warning here, which this project treats as an error.
        needs_empty_string = needs_empty_string || call.returns == "cstring";
    }

    std::vector<std::string> out = generated_header(
        idl, kRegenerate,
        "// ============================================================================",
        "// ============================================================================");
    out.push_back("");
    out.push_back("#include \"bridge/call.hpp\"");
    out.push_back("#include \"bridge/export.hpp\"");
    if (needs_synth)
    {
        out.push_back("#include \"bridge/synth.hpp\"");
    }
    out.push_back("");
    out.push_back("namespace {");
    out.push_back("");
    // Only when something can return one: with no calls at all - a checkout with no
    // surface imported - a constant nobody reads is a warning, and this project
    // treats one as an error.
    if (needs_empty_string)
    {
        out.push_back("// Handed back for a string-returning call nobody answered, so a game that");
        out.push_back("// skips its null check still reads empty text instead of faulting.");
        out.push_back("const char kEmptyString[] = \"\";");
        out.push_back("");
    }
    out.push_back("}  // namespace");
    out.push_back("");

    for (const IdlCall& call : idl.calls())
    {
        out.push_back("// " + call.name);
        out.push_back("STEAMMOCK_EXPORT " + signature(call) + " {");
        const std::string flat_version =
            call.params.empty() && call.returns == "opaque_ptr"
                ? flat_accessor_version(call.name, interfaces)
                : std::string();
        render_body(call, out, flat_version);
        out.push_back("}");
        out.push_back("");
    }
    return joined(out);
}

std::string render_exports_def(const Idl& idl)
{
    std::vector<std::string> names;
    names.reserve(idl.calls().size() + kDiagnosticExportCount);
    for (const IdlCall& call : idl.calls())
    {
        names.push_back(call.name);
    }
    for (std::size_t index = 0; index < kDiagnosticExportCount; ++index)
    {
        names.emplace_back(kDiagnosticExports[index]);
    }
    std::sort(names.begin(), names.end());

    std::vector<std::string> out = {
        "; GENERATED FILE - do not edit by hand.",
        kRegenerateDef,
        ";",
        "; A .def rather than __declspec(dllexport) so the exported names are exactly the",
        "; ones games import, with no decoration on x86 and no difference on x64.",
        "EXPORTS",
    };
    for (const std::string& name : names)
    {
        out.push_back("    " + name);
    }
    return joined(out) + "\n";
}

std::string render_api_surface(const Idl& idl, const Interfaces& interfaces)
{
    const std::vector<IdlCall>& calls = idl.calls();

    // What each flat name is made of, taken from the layouts: which interface declares it, and how
    // many slots *travel under that one name*. More than one means the SDK's own flat header names
    // the overloads separately and this import did not use them, so every slot behind the name is
    // answered with the same entry - which is worth showing, because it is the one case a reader
    // cannot see for themselves.
    std::map<std::string, std::string> interface_of;
    std::map<std::string, std::size_t> overloads_of;
    for (const InterfaceVersion& version : interfaces.versions())
    {
        // Counted per version and then kept as the largest any one version gives. A name several
        // *versions* declare is not an overload, and summing would call every method of
        // `ISteamClient` one.
        std::map<std::string, std::size_t> per_name;
        for (const InterfaceSlot& slot : version.slots)
        {
            // A slot with no call name is one that does not travel: a private API, or a version
            // whose destructor is its own. There is nothing for the surface to say about it.
            if (slot.call.empty())
            {
                continue;
            }
            interface_of[slot.call] = version.name;
            ++per_name[slot.call];
        }
        for (const auto& [call, count] : per_name)
        {
            const auto found = overloads_of.find(call);
            if (found == overloads_of.end() || found->second < count)
            {
                overloads_of[call] = count;
            }
        }
    }

    std::vector<std::string> out = generated_header(
        idl, kRegenerate,
        "// ============================================================================",
        "// ============================================================================");
    out.push_back("");
    out.push_back("#include \"bridge/surface.hpp\"");
    out.push_back("");
    out.push_back("namespace steammock {");
    out.push_back("namespace {");

    for (const IdlCall& call : calls)
    {
        if (call.params.empty())
        {
            continue;
        }
        out.push_back("");
        out.push_back("const SurfaceParam kParams_" + call.name + "[] = {");
        for (const IdlParam& param : call.params)
        {
            out.push_back("    {\"" + param.name + "\", \"" + param.type + "\", " +
                          (param.out ? "true" : "false") + "},");
        }
        out.push_back("};");
    }

    out.push_back("");
    out.push_back("const SurfaceCall kCalls[] = {");
    if (calls.empty())
    {
        // A zero-length array is not valid C++, and an IDL with no calls is a
        // mistake worth still being able to render, so this one is a placeholder
        // with the count below set to zero.
        out.push_back("    {\"\", \"\", \"\", 1, nullptr, 0},");
    }
    else
    {
        for (const IdlCall& call : calls)
        {
            std::string owner;
            const auto declared = interface_of.find(call.name);
            if (declared != interface_of.end())
            {
                owner = declared->second;
            }
            else
            {
                // A flat alias the SDK declares for an overload: `GetStat0`, `SetProperty0`. The
                // layouts name a slot by the canonical name only, so the alias is matched by the
                // digits on the end of it. It is one slot rather than the whole method, so its
                // count stays one: an override on it covers the one slot it names.
                std::size_t cut = call.name.size();
                while (cut > 0 && std::isdigit(static_cast<unsigned char>(call.name[cut - 1])) != 0)
                {
                    --cut;
                }
                if (cut < call.name.size())
                {
                    const auto base = interface_of.find(call.name.substr(0, cut));
                    if (base != interface_of.end())
                    {
                        owner = base->second;
                    }
                }
            }
            const auto overloads = overloads_of.find(call.name);
            out.push_back("    {\"" + call.name + "\", \"" + call.returns + "\", " +
                          (owner.empty() ? std::string("\"\"") : cpp_string_literal(owner)) + ", " +
                          std::to_string(overloads == overloads_of.end() ? 1 : overloads->second) +
                          ", " +
                          (call.params.empty() ? "nullptr" : "kParams_" + call.name) + ", " +
                          std::to_string(call.params.size()) + "},");
        }
    }
    out.push_back("};");
    out.push_back("");
    out.push_back("}  // namespace");
    out.push_back("");
    out.push_back("const char* api_surface_name() noexcept { return " +
                  cpp_string_literal(idl.surface()) + "; }");
    out.push_back("const SurfaceCall* api_surface_calls(std::size_t& count) noexcept {");
    out.push_back("    count = " + std::to_string(calls.size()) + ";");
    out.push_back("    return kCalls;");
    out.push_back("}");
    out.push_back("");
    out.push_back("}  // namespace steammock");
    return joined(out) + "\n";
}

} // namespace steammock
