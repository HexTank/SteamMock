// ============================================================================
//  End-to-end test: the real backend, the real stub DLL, a real game process.
// ----------------------------------------------------------------------------
//    test_end_to_end --server build/steammock.exe \
//                     --stub build/steam_api64.dll \
//                     --game build/fake_game.exe \
//                     --scenario scenarios/example.json
//
//  It starts the backend as a subprocess on a port of its own choosing, runs the
//  fake game with that port in its environment, then checks both sides of the
//  conversation: what the game was told, and what the backend recorded about it.
//
//  This is the only test that exercises the compiled stub against the running
//  server over a real socket - the framing, the handshake, out-parameters, the
//  transcript, and the command line itself. Windows only, because the stub is a
//  DLL that has to be loaded in a separate process, the way a game loads it.
//
//  Exits non-zero if a check fails.
// ============================================================================

#include <windows.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "bridge/json_read.hpp"
#include "child_process.hpp"

using steammock_test::ChildProcess;
using steammock_test::quote;

namespace
{

int g_failures = 0;

void check(const char* what, bool ok, const std::string& detail = std::string())
{
    if (ok)
    {
        std::printf("  [ok  ] %s\n", what);
    }
    else
    {
        ++g_failures;
        std::printf("  [FAIL] %s%s\n", what, detail.empty() ? "" : (" - " + detail).c_str());
    }
}

bool file_exists(const std::string& path)
{
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (file == nullptr)
    {
        return false;
    }
    std::fclose(file);
    return true;
}

bool read_file(const std::string& path, std::string& out)
{
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (file == nullptr)
    {
        return false;
    }
    char buffer[4096];
    std::size_t got = 0;
    while ((got = std::fread(buffer, 1, sizeof(buffer), file)) > 0)
    {
        out.append(buffer, got);
    }
    std::fclose(file);
    return true;
}

std::string trimmed(std::string text)
{
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r'))
    {
        text.erase(text.begin());
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r'))
    {
        text.pop_back();
    }
    return text;
}

// One `key=value` per line, each key unique, which is what fake_game prints.
std::map<std::string, std::string> parse_key_values(const std::string& output)
{
    std::map<std::string, std::string> values;
    std::size_t position = 0;
    while (position <= output.size())
    {
        std::size_t end = output.find('\n', position);
        if (end == std::string::npos)
        {
            end = output.size();
        }
        const std::string line = output.substr(position, end - position);
        position = end + 1;
        const std::size_t equals = line.find('=');
        if (equals == std::string::npos)
        {
            continue;
        }
        values[trimmed(line.substr(0, equals))] = trimmed(line.substr(equals + 1));
    }
    return values;
}

std::string value_of(const std::map<std::string, std::string>& values, const char* key)
{
    const auto found = values.find(key);
    return found == values.end() ? std::string() : found->second;
}

std::vector<steammock::Json> read_transcript(const std::string& path, bool& ok)
{
    std::vector<steammock::Json> records;
    std::string text;
    ok = read_file(path, text);
    if (!ok)
    {
        return records;
    }
    std::size_t position = 0;
    while (position <= text.size())
    {
        std::size_t end = text.find('\n', position);
        if (end == std::string::npos)
        {
            end = text.size();
        }
        const std::string line = text.substr(position, end - position);
        position = end + 1;
        if (trimmed(line).empty())
        {
            continue;
        }
        steammock::Json record;
        if (steammock::parse(line, record))
        {
            records.push_back(std::move(record));
        }
    }
    return records;
}

std::string text_member(const steammock::Json& record, const char* key)
{
    const steammock::Json* member = steammock::json_member(record, key);
    return member != nullptr && member->is_string() ? steammock::as_string(*member) : std::string();
}

bool ends_with(const std::string& text, const std::string& tail)
{
    return text.size() >= tail.size() &&
           text.compare(text.size() - tail.size(), tail.size(), tail) == 0;
}

// Pulls the bound address out of the backend's opening line. The line has to be
// complete before it is believed: reading a half-delivered line would hand the
// game a truncated port number and it would connect to the wrong place.
bool extract_address(const std::string& output, std::string& host, std::string& port)
{
    const std::string marker = "listening on";
    const std::size_t at = output.find(marker);
    if (at == std::string::npos)
    {
        return false;
    }
    const std::size_t start = at + marker.size();
    const std::size_t end = output.find('\n', start);
    if (end == std::string::npos)
    {
        return false;
    }
    const std::string address = trimmed(output.substr(start, end - start));
    const std::size_t colon = address.rfind(':');
    if (colon == std::string::npos || colon + 1 >= address.size())
    {
        return false;
    }
    host = address.substr(0, colon);
    port = address.substr(colon + 1);
    for (const char ch : port)
    {
        if (ch < '0' || ch > '9')
        {
            return false;
        }
    }
    return !host.empty();
}

} // namespace

int run(int argc, char** argv)
{
    std::string server_path;
    std::string stub_path;
    std::string game_path;
    std::string scenario_path;
    double timeout = 30.0;

    for (int index = 1; index < argc; ++index)
    {
        const std::string argument = argv[index];
        const auto take = [&](std::string& target)
        {
            if (index + 1 >= argc)
            {
                return false;
            }
            target = argv[++index];
            return true;
        };
        if (argument == "--server")
        {
            take(server_path);
        }
        else if (argument == "--stub")
        {
            take(stub_path);
        }
        else if (argument == "--game")
        {
            take(game_path);
        }
        else if (argument == "--scenario")
        {
            take(scenario_path);
        }
        else if (argument == "--timeout")
        {
            std::string text;
            if (take(text))
            {
                timeout = std::atof(text.c_str());
            }
        }
    }

    const std::string* const required[] = {&server_path, &stub_path, &game_path, &scenario_path};
    for (const std::string* path : required)
    {
        if (path->empty() || !file_exists(*path))
        {
            std::printf("missing input: %s\n", path->c_str());
            return 2;
        }
    }

    std::printf("[+] SteamMock end-to-end test\n");

    char temp_directory[MAX_PATH] = {};
    GetTempPathA(MAX_PATH, temp_directory);
    const std::string transcript =
        std::string(temp_directory) + "steammock-e2e-" +
        std::to_string(static_cast<unsigned long>(GetCurrentProcessId())) + ".jsonl";
    DeleteFileA(transcript.c_str());

    // --- the backend, started the way a person starts it -------------------
    std::string error;
    ChildProcess backend;
    if (!backend.start(quote(server_path) + " --port 0 --scenario " + quote(scenario_path) +
                           " --transcript " + quote(transcript) + " --log-level debug",
                       error))
    {
        std::printf("cannot start the backend: %s\n", error.c_str());
        return 2;
    }
    if (!backend.wait_for("listening on", timeout))
    {
        std::printf("the backend never started:\n%s\n", backend.output().c_str());
        return 2;
    }

    std::string host;
    std::string port;
    {
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(static_cast<long long>(timeout * 1000.0));
        while (!extract_address(backend.output(), host, port))
        {
            if (std::chrono::steady_clock::now() >= deadline)
            {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }
    if (host.empty() || port.empty())
    {
        std::printf("the backend never said where it was listening:\n%s\n",
                    backend.output().c_str());
        return 2;
    }
    std::printf("    backend %s:%s\n", host.c_str(), port.c_str());

    // --- the game, with the backend's address in its environment ------------
    _putenv_s("STEAMMOCK_STUB", stub_path.c_str());
    _putenv_s("STEAMMOCK_HOST", host.c_str());
    _putenv_s("STEAMMOCK_PORT", port.c_str());
    _putenv_s("STEAMMOCK_LOG_LEVEL", "debug");

    ChildProcess game;
    if (!game.start(quote(game_path), error))
    {
        std::printf("cannot start the fake game: %s\n", error.c_str());
        return 2;
    }
    const int game_exit = game.wait_for_exit(timeout);
    if (game_exit != 0)
    {
        std::printf("%s\n", game.output().c_str());
    }
    const std::map<std::string, std::string> values = parse_key_values(game.output());

    // Whether the stub could hand out any interface object at all. It can only do
    // that from the interface layouts, which are Valve's data, not part of the
    // checkout and not on a CI runner - so the checks that need a call made *through*
    // a vtable are skipped there, and said so, rather than failing.
    const bool have_vtables = value_of(values, "vtable.user") == "true";

    // --- what the game was told -------------------------------------------
    std::printf("\n[:] answers the game received\n");
    // Whether the stub exports a Steam API at all. It can only from the surface
    // file, which is Valve's data, not part of the checkout and not on a CI runner:
    // a build with none has a stub that exports nothing but its own diagnostics, so
    // the checks that need a flat call are skipped there, and said so - the same
    // shape as the vtable half below.
    const bool have_surface = value_of(values, "surface") != "none";
    if (!have_surface)
    {
        std::printf("[!] no API surface was imported (gen/steam_api_surface.json is not in this\n"
                    "    checkout), so the stub exports nothing and every check that needs a\n"
                    "    flat call is skipped.\n");
    }
    // A check that only means something when there is a surface to make the call
    // through: skipped, not failed, and the note above says why.
    const auto check_flat = [have_surface](const char* what, bool ok,
                                           const std::string& detail = std::string())
    {
        if (have_surface)
        {
            check(what, ok, detail);
        }
    };

    check_flat("the stub loaded and every export resolved", game_exit == 0,
               "exit " + std::to_string(game_exit));
    check_flat("SteamAPI_Init was answered true (scripted)", value_of(values, "init") == "true",
               value_of(values, "init"));
    check_flat("the game sees Steam as running", value_of(values, "is_running") == "true");
    check_flat("the session handshake completed", value_of(values, "session_set") == "true");
    check_flat("the install path came back as text",
               value_of(values, "install_path_set") == "true");
    check_flat("the interface getters returned tokens", value_of(values, "interfaces") == "true");
    check_flat("the steam id came from the profile",
               value_of(values, "steam_id") == "76561198000000001", value_of(values, "steam_id"));
    check_flat("the persona name came from the profile",
               value_of(values, "persona") == "DebugPlayer", value_of(values, "persona"));
    check_flat("the app id came from the profile", value_of(values, "app_id") == "480",
               value_of(values, "app_id"));
    check_flat("the language came from the profile", value_of(values, "language") == "english",
               value_of(values, "language"));

    std::printf("\n[:] out parameters\n");
    check_flat("GetStat wrote through the pointer", value_of(values, "stat.Deaths.value") == "0",
               value_of(values, "stat.Deaths.value"));
    check_flat("a known stat reports success", value_of(values, "stat.Deaths.found") == "true");
    check_flat("SetStat reported success", value_of(values, "stat.Deaths.write_ok") == "true");
    check_flat("reading back after the write sees the new value",
               value_of(values, "stat.Deaths.after_write.value") == "4",
               value_of(values, "stat.Deaths.after_write.value"));
    check_flat("the read-back also reports success",
               value_of(values, "stat.Deaths.after_write.found") == "true");
    check_flat("an unknown stat reports failure",
               value_of(values, "stat.NoSuchStat.found") == "false");
    check_flat("an unknown stat leaves the caller's variable alone",
               value_of(values, "stat.NoSuchStat.value_untouched") == "true");
    check_flat("an achievement can be read",
               value_of(values, "achievement.ACH_BOOTED.value") == "false");
    check_flat("unlocking an achievement reported success",
               value_of(values, "achievement.ACH_BOOTED.unlocked") == "true");
    check_flat("it reads back as unlocked",
               value_of(values, "achievement.ACH_BOOTED.after") == "true");
    check_flat("an unknown achievement reports failure",
               value_of(values, "achievement.ACH_MISSING.found") == "false");
    check_flat("an unknown achievement leaves the caller's variable alone",
               value_of(values, "achievement.ACH_MISSING.value_untouched") == "true");
    check_flat("the achievement list is indexed", value_of(values, "achievement.0") == "ACH_BOOTED",
               value_of(values, "achievement.0"));
    check_flat("StoreStats reported success", value_of(values, "store_stats") == "true");

    // --- the same API as a recent SDK asks for it --------------------------
    // A game built against a recent SDK has no flat imports to hook: it asks for
    // its interfaces by version string and calls them through the vtable. These
    // came back through objects the stub built itself, so what is checked here is
    // that the vtable the game was handed has the slots where that SDK's headers
    // put them - a call landing on the wrong slot is a call answered with the
    // wrong thing, and the flat checks above cannot see it.
    //
    // Those objects come from the interface layouts, which are Valve's data and are
    // not part of the checkout: a build with none has nothing to hand out. Saying so
    // is the whole check then - pretending the slots were right would be the one
    // thing worse than not checking them at all.
    std::printf("\n[:] the vtable a recent SDK would use\n");
    if (!have_vtables)
    {
        std::printf("[:]     skipped: no interface layouts in this build, so the stub\n");
        std::printf("[:]     handed out no objects (see gen/steam_interfaces.json)\n");
    }
    else
    {
        check_flat("the stub hands out an object for a version string it knows",
                   value_of(values, "vtable.user") == "true");
        check_flat("and another for a second interface",
                   value_of(values, "vtable.utils") == "true");
        check_flat("a version string it does not know gets null, not a wrong object",
                   value_of(values, "vtable.unknown") == "true");
        check_flat("a call through the vtable is answered from the profile",
                   value_of(values, "vtable.steam_id") == "76561198000000001",
                   value_of(values, "vtable.steam_id"));
        check_flat("the app id comes back through a vtable slot ten entries in",
                   value_of(values, "vtable.app_id") == "480", value_of(values, "vtable.app_id"));
        check_flat("a call nobody answers still gives the game its own default",
                   value_of(values, "vtable.h_user") == "0" &&
                       value_of(values, "vtable.logged_on") == "false",
                   value_of(values, "vtable.h_user") + " " + value_of(values, "vtable.logged_on"));
        check_flat("an out-parameter of a call nobody answers is left alone",
                   value_of(values, "vtable.image_size_untouched") == "true" &&
                       value_of(values, "vtable.image_size_answered") == "false");

        // The other direction: a call the backend does answer, asked through the
        // vtable, has to write its out-parameter back through the pointer the game
        // passed - which is the half of the marshalling the checks above do not
        // reach.
        check_flat("the stub hands out a third interface, by its SDK's version string",
                   value_of(values, "vtable.stats") == "true");
        check_flat("an answered call writes its out-parameter back through the vtable",
                   value_of(values, "vtable.achievement.found") == "true" &&
                       value_of(values, "vtable.achievement.written") == "false",
                   value_of(values, "vtable.achievement.found") + " " +
                       value_of(values, "vtable.achievement.written"));
        check_flat("a vtable call sees what a flat call did to the same session",
                   value_of(values, "vtable.achievement.unlocked") == "true");
        check_flat("a call nobody answers leaves a vtable call's out-parameter alone",
                   value_of(values, "vtable.user_achievement.answered") == "false" &&
                       value_of(values, "vtable.user_achievement.untouched") == "true");

        // A buffer and a list the game owns, which is the other half of a call that fills
        // something in: what comes back is not one value through one pointer but a run of bytes
        // and structures written into memory the *game* allocated, with the count of them going
        // back through a pointer of the game's own.
        std::printf("\n[:] a buffer and a list the game owns\n");
        check_flat("the stub hands out the inventory interface by its version string",
                   value_of(values, "vtable.inventory") == "true");
        check_flat("the item catalogue loads",
                   value_of(values, "inventory.definitions_loaded") == "true");
        check_flat("granting is answered, and the handle comes back through the game's pointer",
                   value_of(values, "inventory.granted") == "true" &&
                       value_of(values, "inventory.granted_handle") == "true");
        check_flat("the result payload names the handle the call handed back",
                   value_of(values, "inventory.ready_names_the_handle") == "true");
        check_flat("and says the result is OK", value_of(values, "inventory.ready_result") == "1",
                   value_of(values, "inventory.ready_result"));
        check_flat("a null array asks how many items there are",
                   value_of(values, "inventory.sized") == "true" &&
                       value_of(values, "inventory.count") == "2",
                   value_of(values, "inventory.count"));
        check_flat("an array of that many is filled, and the count written back",
                   value_of(values, "inventory.listed") == "true" &&
                       value_of(values, "inventory.written") == "2",
                   value_of(values, "inventory.written"));
        check_flat("the game's own sixteen-byte elements carry what the catalogue says",
                   value_of(values, "inventory.item0.definition") == "100" &&
                       value_of(values, "inventory.item0.quantity") == "1" &&
                       value_of(values, "inventory.item0.instance_set") == "true",
                   value_of(values, "inventory.item0.definition") + " " +
                       value_of(values, "inventory.item0.quantity"));
        check_flat("text is written into the game's own buffer",
                   value_of(values, "inventory.named") == "true" &&
                       value_of(values, "inventory.name") == "Ship Decoration 1" &&
                       value_of(values, "inventory.name_size") == "18",
                   value_of(values, "inventory.name") + " " +
                       value_of(values, "inventory.name_size"));
        check_flat("a buffer with no room is reported, not overrun",
                   value_of(values, "inventory.tiny_reported") == "true" &&
                       value_of(values, "inventory.tiny_needed") == "18" &&
                       value_of(values, "inventory.tiny_untouched") == "true",
                   value_of(values, "inventory.tiny_needed"));
        check_flat("everything held arrives as a full update",
                   value_of(values, "inventory.all_answered") == "true" &&
                       value_of(values, "inventory.full_updates") == "1",
                   value_of(values, "inventory.full_updates"));
        check_flat("a call with a null handle is answered without writing one",
                   value_of(values, "inventory.all_answered") == "true");
        check_flat("a handle nobody was given is not answered, and the game's count is untouched",
                   value_of(values, "inventory.invented_answered") == "false" &&
                       value_of(values, "inventory.invented_untouched") == "true");
    }

    // --- one callback id, two objects, and which of them hears it -----------
    // The one thing a hosted game cannot do without, and the one thing that left a player
    // out of a three-player match: both of a hosting process's halves register the same
    // callback ids, and the answer to a game server's own call has to reach the game
    // server's object rather than the client's per-peer one. Two objects are registered for
    // each of two ids here, and each payload goes to the object it is for - the first for a
    // game server's answer, the last for a payload that answers nothing in particular.
    std::printf("\n[:] one callback id, two objects\n");
    check_flat("the game server's ticket check was answered",
               value_of(values, "callback.begin_auth_result") == "0",
               value_of(values, "callback.begin_auth_result"));
    check_flat("its answer went to the object registered first, and not to the other",
               value_of(values, "callback.server_first") == "1" &&
                   value_of(values, "callback.server_second") == "0",
               "first=" + value_of(values, "callback.server_first") +
                   " second=" + value_of(values, "callback.server_second"));
    check_flat("a payload that answers nothing went to the object registered last",
               value_of(values, "callback.sent") == "true" &&
                   value_of(values, "callback.peer_first") == "0" &&
                   value_of(values, "callback.peer_second") != "0",
               "first=" + value_of(values, "callback.peer_first") +
                   " second=" + value_of(values, "callback.peer_second"));
    check_flat("an object that wants another payload size is not called",
               value_of(values, "callback.wrong_size") == "0",
               value_of(values, "callback.wrong_size"));

    // --- what the backend recorded ----------------------------------------
    std::printf("\n[:] what the backend recorded\n");
    const int forwarded = std::atoi(value_of(values, "forwarded").c_str());
    std::vector<steammock::Json> records;
    for (int attempt = 0; attempt < 100; ++attempt)
    {
        bool ok = false;
        records = read_transcript(transcript, ok);
        // Every call the game made has to be there by the time it exits.
        if (ok && static_cast<int>(records.size()) >= forwarded)
        {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    // The transcript can hold more than the count the game printed: the game's
    // last calls happen after it asked for the count.
    check_flat("the backend saw at least every call the stub had counted",
               static_cast<int>(records.size()) >= forwarded,
               std::to_string(records.size()) + " recorded, " + std::to_string(forwarded) +
                   " forwarded");
    // The stub counts what it forwarded and nobody answered. It is not a fixed
    // number - it depends on how many calls the game makes that the backend has
    // no opinion about - so this is a floor and a bound, not an equality.
    const int unhandled = std::atoi(value_of(values, "unhandled").c_str());
    check_flat("the stub counted the calls nobody answered",
               unhandled >= 2 && unhandled <= forwarded,
               value_of(values, "unhandled") + " of " + std::to_string(forwarded));
    check_flat("the last thing the game did was shut down",
               !records.empty() && text_member(records.back(), "call") == "SteamAPI_Shutdown",
               records.empty() ? "no records" : text_member(records.back(), "call"));

    std::map<std::string, std::string> sources;
    for (const steammock::Json& record : records)
    {
        sources[text_member(record, "call")] = text_member(record, "via");
    }
    check_flat("identity was answered from the session state",
               value_of(sources, "SteamAPI_ISteamUser_GetSteamID") == "state");
    check_flat("a policy call was answered from the scenario",
               value_of(sources, "SteamAPI_Init") == "scripted");
    check_flat("RunCallbacks was forwarded but left to the stub",
               value_of(sources, "SteamAPI_RunCallbacks") == "none");

    // The same question asked twice, by the two routes a game can take: once as
    // the flat import an older SDK gives it, once through the object a recent one
    // calls. Both arrive under one name, because the backend answers calls rather
    // than callers.
    int steam_id_records = 0;
    for (const steammock::Json& record : records)
    {
        if (text_member(record, "call") == "SteamAPI_ISteamUser_GetSteamID")
        {
            ++steam_id_records;
        }
    }
    if (have_vtables)
    {
        check_flat("a vtable call and a flat call reach the backend as the same call",
                   steam_id_records == 2, std::to_string(steam_id_records) + " recorded");
    }
    else
    {
        std::printf("[:]     skipped: the second route is a vtable, and this build has none\n");
    }

    // A value class as an argument: CSteamID is eight bytes and the wire carries
    // it as the integer it is, so the steam id the game passed by value through
    // the vtable has to be readable in the record of the call.
    bool value_argument_recorded = false;
    for (const steammock::Json& record : records)
    {
        if (text_member(record, "call") != "SteamAPI_ISteamUserStats_GetUserAchievement")
        {
            continue;
        }
        const steammock::Json* args = steammock::json_member(record, "args");
        if (args != nullptr && steammock::json_member(*args, "steamIDUser") != nullptr &&
            steammock::as_uint64(*steammock::json_member(*args, "steamIDUser")) ==
                76561198000000001ull)
        {
            value_argument_recorded = true;
        }
    }
    if (have_vtables)
    {
        check_flat("a value class passed by value reaches the backend", value_argument_recorded);
    }
    else
    {
        std::printf("[:]     skipped: the call carrying it is made through a vtable\n");
    }

    bool out_parameter_recorded = false;
    bool stats_write_recorded = false;
    bool every_record_names_its_session = true;
    for (const steammock::Json& record : records)
    {
        const std::string call = text_member(record, "call");
        const steammock::Json* out = steammock::json_member(record, "out");
        if (ends_with(call, "GetStat") && out != nullptr &&
            steammock::json_member(*out, "pData") != nullptr &&
            steammock::as_int64(*steammock::json_member(*out, "pData")) == 0)
        {
            out_parameter_recorded = true;
        }
        if (ends_with(call, "SetStat"))
        {
            const steammock::Json* args = steammock::json_member(record, "args");
            if (args != nullptr && steammock::json_member(*args, "nData") != nullptr &&
                steammock::as_int64(*steammock::json_member(*args, "nData")) == 4)
            {
                stats_write_recorded = true;
            }
        }
        if (text_member(record, "session").empty())
        {
            every_record_names_its_session = false;
        }
    }
    check_flat("out parameters appear in the transcript", out_parameter_recorded);
    check_flat("the stats write is in the transcript", stats_write_recorded);
    check_flat("every record names its session", every_record_names_its_session);

    // --- the command line itself ------------------------------------------
    // The backend was already started for real above; these are the two things a
    // person asks it before starting a game at all.
    std::printf("\n[:] the command line\n");
    ChildProcess list_api;
    if (list_api.start(quote(server_path) + " --list-api", error))
    {
        const int exit = list_api.wait_for_exit(timeout);
        const std::string text = list_api.output();
        check("--list-api exits cleanly", exit == 0, "exit " + std::to_string(exit));
        // The name is the SDK the surface was read from, so this says which API
        // this build exports rather than pinning a constant nobody maintains.
        check_flat("--list-api names the surface",
                   text.find("surface '") != std::string::npos &&
                       text.find("surface '?'") == std::string::npos);
        check_flat("--list-api prints a call", text.find("SteamAPI_Init()") != std::string::npos);
        check_flat("--list-api marks an out parameter",
                   text.find("int32* pData") != std::string::npos);
    }
    else
    {
        check_flat("--list-api can be started", false, error);
    }

    ChildProcess show_profiles;
    if (show_profiles.start(
            quote(server_path) + " --show-profiles --scenario " + quote(scenario_path), error))
    {
        const int exit = show_profiles.wait_for_exit(timeout);
        const std::string text = show_profiles.output();
        check("--show-profiles exits cleanly", exit == 0, "exit " + std::to_string(exit));
        check("--show-profiles names the games",
              text.find("profile 'second_game'") != std::string::npos);
        check("--show-profiles prints a match rule",
              text.find("exe_contains") != std::string::npos);
    }
    else
    {
        check("--show-profiles can be started", false, error);
    }

    // Three ways to ask for something this cannot answer, all of which used to be resolved in
    // silence: a value attached to a flag that takes none, both informational modes at once,
    // and an option whose value is actually the next option.
    ChildProcess attached_value;
    if (attached_value.start(quote(server_path) + " --list-api=yes", error))
    {
        const int exit = attached_value.wait_for_exit(timeout);
        check("a flag that takes no value refuses one", exit != 0, "exit " + std::to_string(exit));
    }
    else
    {
        check("the attached-value run can be started", false, error);
    }

    ChildProcess both_modes;
    if (both_modes.start(quote(server_path) + " --list-api --show-profiles", error))
    {
        const int exit = both_modes.wait_for_exit(timeout);
        const std::string text = both_modes.output();
        check("both informational modes at once is refused", exit != 0,
              "exit " + std::to_string(exit));
        check("  and it says which two", text.find("cannot both") != std::string::npos);
    }
    else
    {
        check("the both-modes run can be started", false, error);
    }

    ChildProcess option_as_value;
    if (option_as_value.start(quote(server_path) + " --host --port 50990", error))
    {
        const int exit = option_as_value.wait_for_exit(timeout);
        check("an option cannot be another option's value", exit != 0,
              "exit " + std::to_string(exit));
    }
    else
    {
        check("the option-as-value run can be started", false, error);
    }

    check_flat("the backend logged the connected game",
               backend.output().find("game connected") != std::string::npos);
    check_flat("the backend logged the game leaving",
               backend.output().find("game disconnected") != std::string::npos);

    // --- the two ways a game's identity is chosen without a match rule ------
    // A second process can ask for a profile by name. That is what tells two copies of one
    // executable apart, and it is the path the two-instance rig relies on.
    if (have_surface)
    {
        std::printf("\n[:] a profile asked for by name\n");
        _putenv_s("STEAMMOCK_PROFILE", "second_game");
        ChildProcess named_game;
        if (named_game.start(quote(game_path), error))
        {
            const int exit = named_game.wait_for_exit(timeout);
            const std::map<std::string, std::string> named_values =
                parse_key_values(named_game.output());
            check("the game with STEAMMOCK_PROFILE exits cleanly", exit == 0,
                  "exit " + std::to_string(exit));
            check("the profile it asked for is the one it got",
                  value_of(named_values, "steam_id") == "76561198000000002" &&
                      value_of(named_values, "persona") == "OtherDebugPlayer",
                  value_of(named_values, "steam_id") + " " + value_of(named_values, "persona"));
            check("and its app id and language come from that profile",
                  value_of(named_values, "app_id") == "620" &&
                      value_of(named_values, "language") == "french",
                  value_of(named_values, "app_id") + " " + value_of(named_values, "language"));
        }
        else
        {
            check("the named-profile game can be started", false, error);
        }
        _putenv_s("STEAMMOCK_PROFILE", "");

        // With the bridge switched off every call takes the value a game would see with
        // Steam absent. The backend is still listening; the stub is told not to use it.
        std::printf("\n[:] STEAMMOCK_OFF\n");
        _putenv_s("STEAMMOCK_OFF", "1");
        ChildProcess offline_game;
        if (offline_game.start(quote(game_path), error))
        {
            const int exit = offline_game.wait_for_exit(timeout);
            const std::map<std::string, std::string> offline_values =
                parse_key_values(offline_game.output());
            check("the game with the bridge off exits cleanly", exit == 0,
                  "exit " + std::to_string(exit));
            check("no Steam is reported present",
                  value_of(offline_values, "init") == "false" &&
                      value_of(offline_values, "is_running") == "false",
                  value_of(offline_values, "init") + " " + value_of(offline_values, "is_running"));
            check("and identity is the absent-Steam value",
                  value_of(offline_values, "steam_id") == "0",
                  value_of(offline_values, "steam_id"));
        }
        else
        {
            check("the offline game can be started", false, error);
        }
        _putenv_s("STEAMMOCK_OFF", "");
    }
    else
    {
        std::printf("[:]     skipped: named profiles and STEAMMOCK_OFF need flat exports\n");
    }

    backend.terminate();

    // --- the state file, over two runs of one game --------------------------
    // Every promise a state file makes is a promise about a *second* run, and this is the
    // only place that promise can be asked at the process boundary: the real backend, the
    // real DLL inside the real game, and a file that outlives both. `fake_game` reads
    // `Deaths` before it writes it, and the scenario it is matched to says 0, so a second
    // run that reads 4 answers the whole question with a value that run was handed before
    // its game had written anything. The achievement is the same question asked twice.
    if (!have_surface)
    {
        std::printf("[!] no API surface was imported (gen/steam_api_surface.json is not in this\n"
                    "    checkout), so the two state-file runs are skipped: the fake game\n"
                    "    resolves every export it uses, and a stub that exports nothing gives a\n"
                    "    state file nothing to keep.\n");
    }
    else
    {
        std::printf("\n[:] a state file, over two runs\n");
        const std::string state =
            std::string(temp_directory) + "steammock-e2e-" +
            std::to_string(static_cast<unsigned long>(GetCurrentProcessId())) + ".sqlite";
        DeleteFileA(state.c_str());
        DeleteFileA((state + "-wal").c_str());
        DeleteFileA((state + "-shm").c_str());

        // One run: a backend over this state file, then the game against it. The backend is
        // killed rather than stopped, which is the harder of the two things a state file has
        // to survive - a run closed from a task manager or a window manager leaves the
        // write-ahead log behind, and the next open has to recover from it. That is why the
        // side files are deleted below rather than only the database.
        const auto run_over_the_state_file = [&]() -> std::map<std::string, std::string>
        {
            ChildProcess server;
            if (!server.start(quote(server_path) + " --port 0 --scenario " + quote(scenario_path) +
                                  " --state " + quote(state),
                              error))
            {
                std::printf("cannot start a backend over the state file: %s\n", error.c_str());
                return {};
            }
            if (!server.wait_for("listening on", timeout))
            {
                std::printf("a backend over the state file never started:\n%s\n",
                            server.output().c_str());
                return {};
            }
            std::string state_host;
            std::string state_port;
            const auto deadline =
                std::chrono::steady_clock::now() +
                std::chrono::milliseconds(static_cast<long long>(timeout * 1000.0));
            while (!extract_address(server.output(), state_host, state_port) &&
                   std::chrono::steady_clock::now() < deadline)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            if (state_host.empty() || state_port.empty())
            {
                server.terminate();
                std::printf("a backend over the state file never said where it was listening\n");
                return {};
            }
            _putenv_s("STEAMMOCK_HOST", state_host.c_str());
            _putenv_s("STEAMMOCK_PORT", state_port.c_str());

            ChildProcess game_again;
            if (!game_again.start(quote(game_path), error))
            {
                server.terminate();
                std::printf("cannot start the fake game against the state file: %s\n",
                            error.c_str());
                return {};
            }
            game_again.wait_for_exit(timeout);
            std::map<std::string, std::string> seen = parse_key_values(game_again.output());
            server.terminate();
            return seen;
        };

        const std::map<std::string, std::string> fresh = run_over_the_state_file();
        check("a first run over a fresh state file is handed what the scenario says",
              value_of(fresh, "stat.Deaths.value") == "0" &&
                  value_of(fresh, "achievement.ACH_BOOTED.value") == "false",
              value_of(fresh, "stat.Deaths.value") + " / " +
                  value_of(fresh, "achievement.ACH_BOOTED.value"));

        const std::map<std::string, std::string> kept = run_over_the_state_file();
        check("a second run over the same file is handed the stat the first one's game wrote",
              value_of(kept, "stat.Deaths.value") == "4", value_of(kept, "stat.Deaths.value"));
        check("and the achievement the first one unlocked",
              value_of(kept, "achievement.ACH_BOOTED.value") == "true",
              value_of(kept, "achievement.ACH_BOOTED.value"));

        DeleteFileA(state.c_str());
        DeleteFileA((state + "-wal").c_str());
        DeleteFileA((state + "-shm").c_str());
    }

    DeleteFileA(transcript.c_str());

    std::printf("\n");
    if (g_failures == 0)
    {
        std::printf("[+] all checks passed\n");
    }
    else
    {
        std::printf("[-] %d check(s) FAILED\n", g_failures);
    }
    return g_failures == 0 ? 0 : 1;
}

// An exception escaping `main` terminates the process with no message at all, and the
// only realistic source in a test is a failed allocation. Report it the way a failing
// check is reported instead, so ctest's output says what happened.
int main(int argc, char** argv)
{
    try
    {
        return run(argc, argv);
    }
    catch (const std::exception& error)
    {
        std::printf("\n[-] the test itself threw: %s\n", error.what());
        return 1;
    }
    catch (...)
    {
        std::printf("\n[-] the test itself threw something that is not a std::exception\n");
        return 1;
    }
}
